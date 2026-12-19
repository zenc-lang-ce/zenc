#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <sys/wait.h>
#include <assert.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include "../../src/utils/cJSON.h"
#include "../../src/platform/compiler.h"
#include "../../src/lsp/lsp_protocol.h"

#define MAX_BUFFER (2 * 1024 * 1024)

int pipe_in[2];
int pipe_out[2];
pid_t child_pid;
// Checks that report a failure and carry on; main() exits with 1 if any did.
static int failures = 0;
// Absolute path of ./zc, so that the server can run from another directory.
static char zc_path[4096] = "./zc";
// Working directory of the next server; NULL keeps the runner's (the repo root).
static const char *lsp_cwd = NULL;

static ZC_NORETURN void fail(const char *msg)
{
    fprintf(stderr, "TEST FAIL: %s\n", msg);
    exit(1);
}

static void start_lsp_server(void)
{
    if (pipe(pipe_in) < 0 || pipe(pipe_out) < 0)
    {
        fail("Pipe creation failed");
    }
    child_pid = fork();
    if (child_pid < 0)
    {
        fail("Fork failed");
    }

    if (child_pid == 0)
    {
        dup2(pipe_in[0], STDIN_FILENO);
        dup2(pipe_out[1], STDOUT_FILENO);
        close(pipe_in[0]);
        close(pipe_in[1]);
        close(pipe_out[0]);
        close(pipe_out[1]);
        if (lsp_cwd && chdir(lsp_cwd) != 0)
        {
            fail("chdir to the server's working directory failed");
        }
        execl(zc_path, "zc", "lsp", NULL);
        fail("Execl failed");
    }
    else
    {
        close(pipe_in[0]);
        close(pipe_out[1]);
    }
}

static void send_request(const char *json)
{
    char header[128];
    size_t len = strlen(json);
    int hdr_len = sprintf(header, "Content-Length: %d\r\n\r\n", (int)len);

    // If the server has died, writing to the pipe would raise SIGPIPE (killing
    // the runner with a cryptic 141). We ignore SIGPIPE (set in main) and
    // report the failure clearly instead.
    if (write(pipe_in[1], header, (size_t)hdr_len) != hdr_len ||
        write(pipe_in[1], json, len) != (ssize_t)len)
    {
        fprintf(stderr,
                "TEST FAIL: LSP server died (pipe closed). Check for a crash in `zc lsp`.\n");
        exit(1);
    }
}

char global_buf[MAX_BUFFER];
int global_len = 0;

static char *read_message(void)
{
    while (1)
    {
        // 1. Check if we have a complete header
        char *body_start = strstr(global_buf, "\r\n\r\n");
        if (body_start)
        {
            int header_len = (int)(body_start - global_buf) + 4;
            int content_len = 0;

            // Parse Content-Length
            char *cl_ptr = strstr(global_buf, "Content-Length: ");
            if (cl_ptr && cl_ptr < body_start)
            {
                content_len = atoi(cl_ptr + 16);
            }

            if (content_len > 0)
            {
                int total_msg_len = header_len + content_len;
                if (global_len >= total_msg_len)
                {
                    // We have a full message!
                    char *msg_body = malloc((size_t)content_len + 1);
                    memcpy(msg_body, body_start + 4, (size_t)content_len);
                    msg_body[content_len] = 0;

                    // Shift remaining data to start
                    int remaining = global_len - total_msg_len;
                    memmove(global_buf, global_buf + total_msg_len, (size_t)remaining);
                    global_len = remaining;
                    global_buf[global_len] = 0;

                    return msg_body;
                }
            }
        }

        // 2. Read more data
        if (global_len >= MAX_BUFFER - 1)
        {
            fail("Buffer overflow in read_message");
        }

        int n =
            (int)read(pipe_out[0], global_buf + global_len, (size_t)(MAX_BUFFER - 1 - global_len));
        if (n <= 0)
        {
            // EOF or error, but maybe we have a message pending verification?
            // If n=0 and we are waiting for data, it's bad.
            // But wait_for_response calls us in loop.
            // If we return NULL, wait_for_response aborts?
            // Wait, existing wait_for_response returns NULL on read_message NULL and loops?
            // No, existing wait_for_response returns NULL instantly if read_message returns NULL.
            // We should block here? read blocks.
            // If read returns 0, server closed pipe.
            return NULL;
        }
        global_len += n;
        global_buf[global_len] = 0;
    }
}

static char *wait_for_response(int id)
{
    // Loop until we get a response with the matching ID
    // or until timeout (implicit in blocking read, could add explicit timeout)
    // Increase loop count significantly because we might get many 'publishDiagnostics'
    for (int i = 0; i < 500; i++)
    {
        char *msg = read_message();
        if (!msg)
        {
            return NULL;
        }

        cJSON *json = cJSON_Parse(msg);
        if (json)
        {
            cJSON *id_item = cJSON_GetObjectItem(json, "id");
            if (id_item)
            {
                int got_id = -1;
                if (cJSON_IsNumber(id_item))
                {
                    got_id = id_item->valueint;
                }
                else if (cJSON_IsString(id_item))
                {
                    got_id = atoi(id_item->valuestring);
                }

                if (got_id == id)
                {
                    cJSON_Delete(json);
                    return msg;
                }
                printf("Mismatch ID: got %d expected %d\n", got_id, id);
            }
            cJSON_Delete(json);
        }
        free(msg);
    }
    return NULL;
}

static void test_initialize(void)
{
    printf("Running test_initialize...\n");
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 1, \"method\": \"initialize\", \"params\": "
                 "{\"rootUri\": \"file:///tmp\"}}");
    char *resp = wait_for_response(1);
    if (!resp)
    {
        fail("No response for initialize");
    }

    // Validate basics
    if (!strstr(resp, "capabilities"))
    {
        fail("Init response missing capabilities");
    }
    // The server's version is the compiler's (ZEN_VERSION, the same for both builds), not a
    // number of its own. Without tags, as in a shallow clone, it does not start with `v`.
    if (!strstr(resp, "\"serverInfo\":{\"name\":\"ZenC LS\",\"version\":\"" ZEN_VERSION "\""))
    {
        printf("Initialize response: %s\n", resp);
        fail("Init response must give the compiler's version");
    }
    // The legend of the semantic tokens: a token's type is an index of tokenTypes, and its
    // modifiers bits by the index of tokenModifiers (test_semantic_token_modifiers).
    if (!strstr(resp, "\"tokenTypes\":[\"variable\",\"function\",") ||
        !strstr(resp, "\"tokenModifiers\":[\"declaration\",\"definition\",\"readonly\","))
    {
        printf("Initialize response: %s\n", resp);
        fail("Init response must give the legend of the semantic tokens");
    }
    // `.` opens the members of a value and `:` those of a type (`Color::`); `/` and `"` the path
    // of an import (test_import_path_completion).
    if (!strstr(resp, "\"completionProvider\":{\"triggerCharacters\":[\".\",\":\",\"/\",\"\\\"\"]}"))
    {
        printf("Initialize response: %s\n", resp);
        fail("Init response must give `.`, `:`, `/` and `\"` as the characters that open the "
             "completion");
    }
    printf("PASS: test_initialize\n");
    free(resp);
}

static void test_hover(void)
{
    printf("Running test_hover...\n");
    int fd = open("/tmp/test_lsp.zc", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0)
    {
        // Use 'fn' instead of 'def'
        write(fd, "fn main() { return 0; }", 23);
        close(fd);
    }

    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_lsp.zc\", \"languageId\": "
                 "\"zenc\", \"version\": 1, \"text\": \"fn main() { return 0; }\"}}}");

    // Wait a bit not strictly necessary if we use wait_for_response logic correctly,
    // but helps ensure server has processed the open event if it's async internal logic.
    usleep(100000);

    // Hover over 'main'
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 2, \"method\": \"textDocument/hover\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_lsp.zc\"}, "
                 "\"position\": {\"line\": 0, \"character\": 5}}}");

    char *resp = wait_for_response(2);
    if (!resp)
    {
        printf("WARN: No response for hover.\n");
        return;
    }

    if (strstr(resp, "contents"))
    {
        printf("PASS: test_hover\n");
    }
    else
    {
        printf("WARN: Hover response missing contents: %s\n", resp);
    }
    free(resp);
}

static void expect_signature_hover(int id, int line, int character, const char *expected)
{
    char req[512];
    snprintf(req, sizeof(req),
             "{\"jsonrpc\": \"2.0\", \"id\": %d, \"method\": \"textDocument/hover\", "
             "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_hover_sig.zc\"}, "
             "\"position\": {\"line\": %d, \"character\": %d}}}",
             id, line, character);
    send_request(req);
    char *resp = wait_for_response(id);
    if (!resp || !strstr(resp, expected))
    {
        printf("Expected hover \"%s\", got: %s\n", expected, resp ? resp : "(no response)");
        fail("Hover must show the function signature as written");
    }
    free(resp);
}

static void test_hover_signature(void)
{
    printf("Running test_hover_signature...\n");
    // Line 0: struct Box { v: int; }
    // Line 1: impl Box {
    // Line 2:     fn get(self) -> int { return self.v; }
    // Line 3: }
    // Line 4: fn scale(value: int,
    // Line 5:     factor: f64) -> int
    // Line 6: {
    // Line 7:     return value;
    // Line 8: }
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_hover_sig.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
                 "\"struct Box { v: int; }\\nimpl Box {\\n    fn get(self) -> int { return "
                 "self.v; }\\n}\\nfn scale(value: int,\\n    factor: f64) -> int\\n{\\n    "
                 "return value;\\n}\\n\"}}}");
    usleep(100000);

    // Zen C type names, not the C ones (int32_t, double), on one line.
    expect_signature_hover(4, 4, 3, "fn scale(value: int, factor: f64) -> int");
    // The method's own name, not the mangled one (Box__get).
    expect_signature_hover(5, 2, 7, "fn get(self) -> int");
    printf("PASS: test_hover_signature\n");
}

static void expect_hover_in(const char *uri, int id, int line, int character, const char *expected)
{
    char req[512];
    snprintf(req, sizeof(req),
             "{\"jsonrpc\": \"2.0\", \"id\": %d, \"method\": \"textDocument/hover\", "
             "\"params\": {\"textDocument\": {\"uri\": \"%s\"}, "
             "\"position\": {\"line\": %d, \"character\": %d}}}",
             id, uri, line, character);
    send_request(req);
    char *resp = wait_for_response(id);
    if (!resp || !strstr(resp, expected))
    {
        printf("Expected hover \"%s\" at %d:%d, got: %s\n", expected, line, character,
               resp ? resp : "(no response)");
        fail("Hover must show the symbol under the cursor");
    }
    free(resp);
}

static void test_fstring_interpolation_lookup(void)
{
    printf("Running test_fstring_interpolation_lookup...\n");
    // Line 0: fn add(a: int, b: int) -> int { return a + b; }
    // Line 1: fn main() {
    // Line 2:     let x = add(2, 3);
    // Line 3:     let s = f"sum {add(2, 3)} {x}";
    // Line 4:     let t = f"a\t{x} {{b}} {add(x, 1)}";
    // Line 5: }
    const char *uri = "file:///tmp/test_fstring_lookup.zc";
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_fstring_lookup.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
                 "\"fn add(a: int, b: int) -> int { return a + b; }\\nfn main() {\\n    let x = "
                 "add(2, 3);\\n    let s = f\\\"sum {add(2, 3)} {x}\\\";\\n    let t = "
                 "f\\\"a\\\\t{x} {{b}} {add(x, 1)}\\\";\\n}\\n\"}}}");
    usleep(100000);

    // A call and a variable, as outside the f-string.
    expect_hover_in(uri, 301, 3, 19, "fn add(a: int, b: int) -> int");
    expect_hover_in(uri, 302, 3, 31, "let x");
    // After an escape, after `{{b}}`, and as the argument of a call.
    expect_hover_in(uri, 303, 4, 18, "let x");
    expect_hover_in(uri, 304, 4, 28, "fn add(a: int, b: int) -> int");
    expect_hover_in(uri, 305, 4, 32, "let x");

    // Go to definition leads to the declaration, in this file.
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 306, \"method\": \"textDocument/definition\", "
                 "\"params\": {\"textDocument\": {\"uri\": "
                 "\"file:///tmp/test_fstring_lookup.zc\"}, "
                 "\"position\": {\"line\": 3, \"character\": 31}}}");
    char *resp = wait_for_response(306);
    if (!resp || !strstr(resp, "test_fstring_lookup.zc"))
    {
        printf("Definition response: %s\n", resp ? resp : "(no response)");
        fail("Go to definition must work on a variable inside an f-string interpolation");
    }
    free(resp);
    printf("PASS: test_fstring_interpolation_lookup\n");
}

// A method or a function used as a value (`Cpu::lda`, passed or stored, not called) refers to its
// declaration where the path writes its name, as a call does.
static void test_method_reference(void)
{
    printf("Running test_method_reference...\n");
    // Line 0: struct Cpu { a: int; }
    // Line 1: impl Cpu {
    // Line 2:     fn lda(self, v: int) -> int { return v; }
    // Line 3: }
    // Line 4: fn twice(x: int) -> int { return x * 2; }
    // Line 5: fn main() {
    // Line 6:     let f = Cpu::lda;
    // Line 7:     let g = twice;
    // Line 8: }
    const char *uri = "file:///tmp/test_method_reference.zc";
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_method_reference.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
                 "\"struct Cpu { a: int; }\\nimpl Cpu {\\n    fn lda(self, v: int) -> int { return "
                 "v; }\\n}\\nfn twice(x: int) -> int { return x * 2; }\\nfn main() {\\n    let f = "
                 "Cpu::lda;\\n    let g = twice;\\n}\\n\"}}}");
    usleep(100000);

    // The method, where the path writes it; the path's start is still the type.
    expect_hover_in(uri, 991, 6, 18, "fn lda(self, v: int) -> int");
    expect_hover_in(uri, 992, 6, 13, "struct Cpu");
    expect_hover_in(uri, 993, 7, 13, "fn twice(x: int) -> int");

    // Go to definition leads to the method's declaration.
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 994, \"method\": \"textDocument/definition\", "
                 "\"params\": {\"textDocument\": {\"uri\": "
                 "\"file:///tmp/test_method_reference.zc\"}, "
                 "\"position\": {\"line\": 6, \"character\": 18}}}");
    char *resp = wait_for_response(994);
    if (!resp || !strstr(resp, "test_method_reference.zc") || !strstr(resp, "\"line\":2"))
    {
        printf("Definition response: %s\n", resp ? resp : "(no response)");
        fail("Go to definition must lead from Cpu::lda to the method's declaration");
    }
    free(resp);
    printf("PASS: test_method_reference\n");
}

static void test_hover_parameters(void)
{
    printf("Running test_hover_parameters...\n");
    // Line 0: struct Counter { total: int; }
    // Line 1: impl Counter {
    // Line 2:     fn add(self, n: int) -> int {
    // Line 3:         self.total = self.total + n;
    // Line 4:         return self.total;
    // Line 5:     }
    // Line 6: }
    // Line 7: fn twice(value: f64) -> f64 { return value * 2.0; }
    const char *uri = "file:///tmp/test_hover_params.zc";
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_hover_params.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
                 "\"struct Counter { total: int; }\\nimpl Counter {\\n    fn add(self, n: int) -> "
                 "int {\\n        self.total = self.total + n;\\n        return self.total;\\n    "
                 "}\\n}\\nfn twice(value: f64) -> f64 { return value * 2.0; }\\nfn run() -> f64 { "
                 "return twice(1.0); }\\nfn other() { let q = 2; let x = 3; }\\nfn lambdas() "
                 "{\\n    let a = fn(q: int) -> int { return q * 2; };\\n    let b = (m: int, n: "
                 "int) => m + n;\\n    let c = x => x * 2;\\n}\\n\"}}}");
    usleep(100000);

    // `self` has the type of its impl, where it is declared and where it is used.
    expect_hover_in(uri, 311, 2, 12, "self: Counter*");
    expect_hover_in(uri, 312, 3, 9, "self: Counter*");
    expect_hover_in(uri, 313, 4, 16, "self: Counter*");
    // A parameter has its own type, not the one of a variable of that name elsewhere.
    expect_hover_in(uri, 314, 2, 17, "n: i32");
    expect_hover_in(uri, 315, 3, 34, "n: i32");
    // The whole hover: the function's signature has `value: f64` in it too.
    expect_hover_in(uri, 316, 7, 38, "```zc\\nvalue: f64\\n```");

    // A parameter is not an occurrence of its function: renaming `twice` edits its
    // declaration and its call, and nothing in the parameter list.
    // Line 7: fn twice(value: f64) -> f64 { return value * 2.0; }
    // Line 8: fn run() -> f64 { return twice(1.0); }
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 317, \"method\": \"textDocument/rename\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_hover_params.zc\"}, "
                 "\"position\": {\"line\": 7, \"character\": 4}, \"newName\": \"renamed\"}}");
    char *resp = wait_for_response(317);
    int edits = 0;
    for (const char *p = resp; p && (p = strstr(p, "newText")) != NULL; p++)
    {
        edits++;
    }
    if (edits != 2)
    {
        printf("Expected 2 edits when renaming `twice`, got %d: %s\n", edits,
               resp ? resp : "(no response)");
        fail("Renaming a function must not edit its parameters");
    }
    free(resp);

    // The parameters of a lambda, in its three forms, are not the `let q` and `let x` of
    // `other`. Line 9: fn other() { let q = 2; let x = 3; }
    // Line 11: let a = fn(q: int) -> int { return q * 2; };
    // Line 12: let b = (m: int, n: int) => m + n;
    // Line 13: let c = x => x * 2;
    expect_hover_in(uri, 318, 11, 39, "```zc\\nq: i32\\n```");
    expect_hover_in(uri, 319, 12, 32, "```zc\\nm: i32\\n```");
    expect_hover_in(uri, 320, 12, 36, "```zc\\nn: i32\\n```");
    expect_hover_in(uri, 321, 13, 17, "```zc\\nx: i32\\n```");

    // `self` is not renamed: with another name the method has no receiver.
    // Line 3:         self.total = self.total + n;
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 322, \"method\": \"textDocument/rename\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_hover_params.zc\"}, "
                 "\"position\": {\"line\": 3, \"character\": 9}, \"newName\": \"this\"}}");
    resp = wait_for_response(322);
    if (!resp || !strstr(resp, "\"result\":null"))
    {
        printf("Renaming `self` answered: %s\n", resp ? resp : "(no response)");
        fail("Rename must refuse `self`");
    }
    free(resp);
    printf("PASS: test_hover_parameters\n");
}

static int compare_ints(const void *a, const void *b)
{
    return *(const int *)a - *(const int *)b;
}

// The lines where the ranges of `items` (locations, or the edits of a rename) start, in order, as
// a string such as "1,2": empty when there are none. The server answers in the order of its
// index, which says nothing.
static void range_lines(const cJSON *items, char *out, size_t size)
{
    int lines[64];
    int count = 0;
    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, items)
    {
        const cJSON *range = cJSON_GetObjectItem(item, "range");
        const cJSON *start = range ? cJSON_GetObjectItem(range, "start") : NULL;
        const cJSON *line = start ? cJSON_GetObjectItem(start, "line") : NULL;
        if (cJSON_IsNumber(line) && count < 64)
        {
            lines[count++] = line->valueint;
        }
    }
    qsort(lines, (size_t)count, sizeof(int), compare_ints);

    size_t used = 0;
    out[0] = 0;
    for (int i = 0; i < count && used + 16 < size; i++)
    {
        used += (size_t)snprintf(out + used, size - used, "%s%d", used ? "," : "", lines[i]);
    }
}

// Sends a references (or rename) request at (line, character) of `uri` and checks the lines of
// what it answers.
static void expect_occurrence_lines(const char *uri, int id, const char *method, int line,
                                    int character, const char *expected)
{
    char req[512];
    snprintf(req, sizeof(req),
             "{\"jsonrpc\": \"2.0\", \"id\": %d, \"method\": \"textDocument/%s\", "
             "\"params\": {\"textDocument\": {\"uri\": \"%s\"}, "
             "\"position\": {\"line\": %d, \"character\": %d}, "
             "\"context\": {\"includeDeclaration\": true}, \"newName\": \"renamed\"}}",
             id, method, uri, line, character);
    send_request(req);
    char *resp = wait_for_response(id);
    cJSON *json = resp ? cJSON_Parse(resp) : NULL;
    const cJSON *result = json ? cJSON_GetObjectItem(json, "result") : NULL;
    if (strcmp(method, "rename") == 0)
    {
        const cJSON *changes = result ? cJSON_GetObjectItem(result, "changes") : NULL;
        result = changes ? cJSON_GetObjectItem(changes, uri) : NULL;
    }
    char lines[256];
    range_lines(result, lines, sizeof(lines));
    if (strcmp(lines, expected) != 0)
    {
        printf("Expected %s at %d:%d on lines \"%s\", got \"%s\": %s\n", method, line, character,
               expected, lines, resp ? resp : "(no response)");
        fail("References and rename must find the symbol under the cursor, not its name");
    }
    cJSON_Delete(json);
    free(resp);
}

static void test_occurrences_by_scope(void)
{
    printf("Running test_occurrences_by_scope...\n");
    // Line 0: fn first() -> int {
    // Line 1:     let count = 1;
    // Line 2:     return count;
    // Line 3: }
    // Line 4: fn second() -> int {
    // Line 5:     let count = 2;
    // Line 6:     return count + 1;
    // Line 7: }
    // Line 8: fn take(count: int) -> int { return count * 2; }
    const char *uri = "file:///tmp/test_occurrences_scope.zc";
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_occurrences_scope.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
                 "\"fn first() -> int {\\n    let count = 1;\\n    return count;\\n}\\n"
                 "fn second() -> int {\\n    let count = 2;\\n    return count + 1;\\n}\\n"
                 "fn take(count: int) -> int { return count * 2; }\\n\"}}}");
    usleep(100000);

    // Each `count` is its own: a local of `first`, one of `second`, and a parameter.
    expect_occurrence_lines(uri, 331, "rename", 1, 8, "1,2");
    expect_occurrence_lines(uri, 332, "references", 6, 11, "5,6");
    expect_occurrence_lines(uri, 333, "rename", 8, 8, "8,8");
    expect_occurrence_lines(uri, 334, "references", 8, 36, "8,8");

    // The use of the parameter leads to the parameter, not to the first `count` of the file.
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 335, \"method\": \"textDocument/definition\", "
                 "\"params\": {\"textDocument\": {\"uri\": "
                 "\"file:///tmp/test_occurrences_scope.zc\"}, "
                 "\"position\": {\"line\": 8, \"character\": 36}}}");
    char *resp = wait_for_response(335);
    if (!resp || !strstr(resp, "\"start\":{\"line\":8,\"character\":8}"))
    {
        printf("Definition response: %s\n", resp ? resp : "(no response)");
        fail("Go to definition on a parameter's use must lead to the parameter");
    }
    free(resp);
    printf("PASS: test_occurrences_by_scope\n");
}

static void test_enum_rename(void)
{
    printf("Running test_enum_rename...\n");
    // Line 0: enum Mode { On, Off }
    // Line 1: fn flip(m: Mode) -> Mode {
    // Line 2:     match m { Mode::On => { return Mode::Off; }, _ => {} }
    // Line 3:     return Mode::On;
    // Line 4: }
    // Line 5: impl Mode { fn on() -> Mode { return Mode::On; } }
    const char *uri = "file:///tmp/test_enum_rename.zc";
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_enum_rename.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
                 "\"enum Mode { On, Off }\\nfn flip(m: Mode) -> Mode {\\n"
                 "    match m { Mode::On => { return Mode::Off; }, _ => {} }\\n"
                 "    return Mode::On;\\n}\\n"
                 "impl Mode { fn on() -> Mode { return Mode::On; } }\\n\"}}}");
    usleep(100000);

    // Every place that writes the enum's name, once: its declaration, the types, the patterns,
    // the variants of expressions and the impl.
    expect_occurrence_lines(uri, 345, "rename", 0, 6, "0,1,1,2,2,3,5,5,5");
    printf("PASS: test_enum_rename\n");
}

static void test_field_occurrences(void)
{
    printf("Running test_field_occurrences...\n");
    // Line 0: struct Point { x: int; y: int; }
    // Line 1: struct Size { x: int; }
    // Line 2: impl Point {
    // Line 3:     fn sum(self) -> int { return self.x + self.y; }
    // Line 4: }
    // Line 5: fn make() -> Point { return Point { x: 1, y: 2 }; }
    // Line 6: fn width(s: Size*) -> int { return s.x; }
    // Line 7: fn read(p: Point) -> int { let q = &p; return p.x + q.x; }
    // Line 8: fn grow(p: Point*) { p.x = p.x + 1; }
    // Line 9: fn split(p: Point) -> int { let Point{x: a, y: b} = p; return a + b; }
    // Line 10: fn short(p: Point) -> int { let Point{x, y} = p; return x + y; }
    // Line 11: struct Base { v: int; }
    // Line 12: struct Derived { use Base; w: int; }
    // Line 13: fn mix(d: Derived) -> int { return d.v + Derived { v: 1, w: 2 }.v; }
    const char *uri = "file:///tmp/test_field_occurrences.zc";
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_field_occurrences.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
                 "\"struct Point { x: int; y: int; }\\nstruct Size { x: int; }\\nimpl Point {\\n"
                 "    fn sum(self) -> int { return self.x + self.y; }\\n}\\n"
                 "fn make() -> Point { return Point { x: 1, y: 2 }; }\\n"
                 "fn width(s: Size*) -> int { return s.x; }\\n"
                 "fn read(p: Point) -> int { let q = &p; return p.x + q.x; }\\n"
                 "fn grow(p: Point*) { p.x = p.x + 1; }\\n"
                 "fn split(p: Point) -> int { let Point{x: a, y: b} = p; return a + b; }\\n"
                 "fn short(p: Point) -> int { let Point{x, y} = p; return x + y; }\\n"
                 "struct Base { v: int; }\\nstruct Derived { use Base; w: int; }\\n"
                 "fn mix(d: Derived) -> int { return d.v + Derived { v: 1, w: 2 }.v; }\\n\"}}}");
    usleep(100000);

    // The `x` of Point, from its declaration, a literal, a use through a pointer and a
    // destructuring; the `x` of Size is another field.
    expect_occurrence_lines(uri, 336, "references", 0, 15, "0,3,5,7,7,8,8,9,10");
    expect_occurrence_lines(uri, 337, "rename", 0, 15, "0,3,5,7,7,8,8,9,10");
    expect_occurrence_lines(uri, 338, "rename", 5, 36, "0,3,5,7,7,8,8,9,10");
    expect_occurrence_lines(uri, 339, "rename", 8, 29, "0,3,5,7,7,8,8,9,10");
    expect_occurrence_lines(uri, 340, "rename", 9, 38, "0,3,5,7,7,8,8,9,10");
    expect_occurrence_lines(uri, 341, "rename", 6, 37, "1,6");
    // A field mixed in with `use` is declared once, by the struct it comes from.
    expect_occurrence_lines(uri, 342, "rename", 13, 37, "11,13,13,13");

    // In `Point{x, y}` the field's name is the variable's too: the variable keeps it.
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 343, \"method\": \"textDocument/rename\", "
                 "\"params\": {\"textDocument\": {\"uri\": "
                 "\"file:///tmp/test_field_occurrences.zc\"}, "
                 "\"position\": {\"line\": 0, \"character\": 15}, \"newName\": \"col\"}}");
    char *resp = wait_for_response(343);
    if (!resp || !strstr(resp, "\"newText\":\"col: x\""))
    {
        printf("Renaming a field destructured as `Point{x}` answered: %s\n",
               resp ? resp : "(no response)");
        fail("Rename must keep the variable of a shorthand destructuring");
    }
    free(resp);

    // `let {x} = p` cannot name the variable apart from its field: rename refuses.
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_field_anonymous.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
                 "\"struct Spot { z: int; }\\n"
                 "fn take(s: Spot) -> int { let {z} = s; return z; }\\n\"}}}");
    usleep(100000);
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 344, \"method\": \"textDocument/rename\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_field_anonymous.zc\"}, "
                 "\"position\": {\"line\": 0, \"character\": 14}, \"newName\": \"col\"}}");
    resp = wait_for_response(344);
    if (!resp || !strstr(resp, "\"result\":null"))
    {
        printf("Renaming a field destructured as `{z}` answered: %s\n",
               resp ? resp : "(no response)");
        fail("Rename must refuse a field that `let {z}` destructures");
    }
    free(resp);
    printf("PASS: test_field_occurrences\n");
}

static void test_hover_beside_generated_code(void)
{
    printf("Running test_hover_beside_generated_code...\n");
    // `@derive` writes its methods as a text of their own and parses it: their tokens have the
    // name of this file and the positions of that text, from line 1. They are not in the file,
    // and they must not hide what is written on its first line.
    // Line 0: struct Point { x: int; } fn helper(count: int) -> int { return count; }
    // Line 1: @derive(Eq, Clone)
    // Line 2: struct Pair { a: int; b: int; }
    const char *uri = "file:///tmp/test_hover_generated.zc";
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_hover_generated.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
                 "\"struct Point { x: int; } fn helper(count: int) -> int { return count; "
                 "}\\n@derive(Eq, Clone)\\nstruct Pair { a: int; b: int; }\\n\"}}}");
    usleep(100000);

    expect_hover_in(uri, 323, 0, 28, "fn helper(count: int) -> int");
    expect_hover_in(uri, 324, 0, 35, "```zc\\ncount: i32\\n```");
    expect_hover_in(uri, 325, 0, 63, "```zc\\ncount: i32\\n```");
    printf("PASS: test_hover_beside_generated_code\n");
}

static void test_hover_type_names(void)
{
    printf("Running test_hover_type_names...\n");
    // Line 0: struct Holder<T> { v: T; }
    // Line 1: fn take(b: Holder<Holder<f64>>, t: (int, bool)) -> int { return 0; }
    const char *uri = "file:///tmp/test_hover_type_names.zc";
    send_request(
        "{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
        "{\"textDocument\": {\"uri\": \"file:///tmp/test_hover_type_names.zc\", "
        "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
        "\"struct Holder<T> { v: T; }\\nfn take(b: Holder<Holder<f64>>, t: (int, bool)) -> int "
        "{ return 0; }\\n\"}}}");
    usleep(100000);

    // As the program writes them, not by the C name of the instance (`Holder__Holder__double`) or
    // of the tuple (`Tuple__int32_t__bool`).
    expect_hover_in(uri, 331, 1, 8, "```zc\\nb: Holder<Holder<f64>>\\n```");
    expect_hover_in(uri, 332, 1, 32, "```zc\\nt: (i32, bool)\\n```");
    printf("PASS: test_hover_type_names\n");
}

static void test_hover_module_type_names(void)
{
    printf("Running test_hover_module_type_names...\n");
    int fd = open("/tmp/_hover_geo.zc", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
    {
        fail("Could not write /tmp/_hover_geo.zc");
    }
    const char *module = "struct Knot { x: int; }\nenum Phase { Low, High }\n";
    write(fd, module, strlen(module));
    close(fd);

    // Line 0: import "./_hover_geo.zc" as geo;
    // Line 1: fn take(k: geo::Knot, p: geo::Phase) -> int { return 0; }
    const char *uri = "file:///tmp/test_hover_module_types.zc";
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_hover_module_types.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
                 "\"import \\\"./_hover_geo.zc\\\" as geo;\\nfn take(k: geo::Knot, p: "
                 "geo::Phase) -> int { return 0; }\\n\"}}}");
    usleep(100000);

    // A struct and an enum of a module, as the importer writes them, not by their C names
    // (`_hover_geo__Knot`, `_hover_geo__Phase`).
    expect_hover_in(uri, 341, 1, 8, "```zc\\nk: geo::Knot\\n```");
    expect_hover_in(uri, 342, 1, 22, "```zc\\np: geo::Phase\\n```");
    printf("PASS: test_hover_module_type_names\n");
}

static void test_type_path_lookup(void)
{
    printf("Running test_type_path_lookup...\n");
    // Line 0: struct Ticket { v: int; }
    // Line 1: impl Ticket { fn of(v: int) -> Ticket { return Ticket { v: v }; } }
    // Line 2: struct Crate<T> { v: T; }
    // Line 3: impl Crate<T> { fn make(v: T) -> Crate<T> { return Crate<T> { v: v }; } }
    // Line 4: fn paths() { let a = Ticket::of(1); let b = Crate<Ticket>::make(a); }
    const char *uri = "file:///tmp/test_type_paths.zc";
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_type_paths.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
                 "\"struct Ticket { v: int; }\\nimpl Ticket { fn of(v: int) -> Ticket { return "
                 "Ticket { v: v }; } }\\nstruct Crate<T> { v: T; }\\nimpl Crate<T> { fn make(v: T) "
                 "-> Crate<T> { return Crate<T> { v: v }; } }\\nfn paths() { let a = "
                 "Ticket::of(1); let b = Crate<Ticket>::make(a); }\\n\"}}}");
    usleep(100000);

    // In a path, the type is the type and its member the function: the method of a generic
    // impl too, which is a template and not a function until it is instantiated.
    expect_hover_in(uri, 351, 4, 21, "struct Ticket");
    expect_hover_in(uri, 352, 4, 29, "fn of(v: int) -> Ticket");
    expect_hover_in(uri, 353, 4, 44, "struct Crate");
    expect_hover_in(uri, 354, 4, 59, "fn make(v: T) -> Crate<T>");
    printf("PASS: test_type_path_lookup\n");
}

static void test_definition_in_other_file(void)
{
    printf("Running test_definition_in_other_file...\n");
    int fd = open("/tmp/_paths_bin.zc", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
    {
        fail("Could not write /tmp/_paths_bin.zc");
    }
    // Line 2 of this file declares `new` where the importer below declares its own.
    const char *module = "struct Bin<T> { v: T; }\nimpl Bin<T> {\n    fn new() -> Bin<T> { "
                         "return Bin<T> { v: (T)0 }; }\n}\n";
    write(fd, module, strlen(module));
    close(fd);
    // Open too, as a file of the workspace would be indexed.
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/_paths_bin.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
                 "\"struct Bin<T> { v: T; }\\nimpl Bin<T> {\\n    fn new() -> Bin<T> { return "
                 "Bin<T> { v: (T)0 }; }\\n}\\n\"}}}");

    // Line 0: import "./_paths_bin.zc"
    // Line 1: impl Slot {
    // Line 2:     fn new() -> Slot {
    // Line 3:         return Slot { b: Bin<int>::new() };
    // Line 4:     }
    // Line 5: }
    // Line 6: struct Slot { b: Bin<int>; }
    const char *uri = "file:///tmp/test_paths_other_file.zc";
    send_request(
        "{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
        "{\"textDocument\": {\"uri\": \"file:///tmp/test_paths_other_file.zc\", "
        "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
        "\"import \\\"./_paths_bin.zc\\\"\\nimpl Slot {\\n    fn new() -> Slot {\\n        "
        "return Slot { b: Bin<int>::new() };\\n    }\\n}\\nstruct Slot { b: Bin<int>; "
        "}\\n\"}}}");
    usleep(100000);

    // The definition is the one at that position in the other file, not the one at the same
    // position in this file (`fn new() -> Slot`).
    expect_hover_in(uri, 361, 3, 35, "fn new() -> Bin<T>");
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 362, \"method\": \"textDocument/definition\", "
                 "\"params\": {\"textDocument\": {\"uri\": "
                 "\"file:///tmp/test_paths_other_file.zc\"}, "
                 "\"position\": {\"line\": 3, \"character\": 35}}}");
    char *resp = wait_for_response(362);
    if (!resp || !strstr(resp, "_paths_bin.zc"))
    {
        printf("Definition response: %s\n", resp ? resp : "(no response)");
        fail("Go to definition must reach the file that declares the method");
    }
    free(resp);
    printf("PASS: test_definition_in_other_file\n");
}

static void test_type_name_lookup(void)
{
    printf("Running test_type_name_lookup...\n");
    // Line 0: struct Box { v: int; }
    // Line 1: enum Mode { On, Off }
    // Line 2: alias Id = int;
    // Line 3: fn show(b: Box, m: Mode) -> Box {
    // Line 4:     let c: Box = Box { v: 1 };
    // Line 5:     let a = Mode::On;
    // Line 6:     let i: Id = 3;
    // Line 7:     return c;
    // Line 8: }
    const char *uri = "file:///tmp/test_type_lookup.zc";
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_type_lookup.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
                 "\"struct Box { v: int; }\\nenum Mode { On, Off }\\nalias Id = int;\\n"
                 "fn show(b: Box, m: Mode) -> Box {\\n    let c: Box = Box { v: 1 };\\n    "
                 "let a = Mode::On;\\n    let i: Id = 3;\\n    return c;\\n}\\n\"}}}");
    usleep(100000);

    // The name of a type in a parameter, a return type and a variable's type.
    expect_hover_in(uri, 401, 3, 11, "struct Box");
    expect_hover_in(uri, 402, 3, 19, "enum Mode");
    expect_hover_in(uri, 403, 3, 28, "struct Box");
    expect_hover_in(uri, 404, 4, 11, "struct Box");
    // In a struct literal, in the path of an enum's variant, and an alias.
    expect_hover_in(uri, 405, 4, 17, "struct Box");
    expect_hover_in(uri, 406, 5, 12, "enum Mode");
    expect_hover_in(uri, 407, 6, 11, "alias Id");
    // The alias's own name is a definition too.
    expect_hover_in(uri, 408, 2, 6, "alias Id");

    // Go to definition leads to the declaration of the type.
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 409, \"method\": \"textDocument/definition\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_type_lookup.zc\"}, "
                 "\"position\": {\"line\": 4, \"character\": 17}}}");
    char *resp = wait_for_response(409);
    if (!resp || !strstr(resp, "\"line\":0") || !strstr(resp, "test_type_lookup.zc"))
    {
        printf("Definition response: %s\n", resp ? resp : "(no response)");
        fail("Go to definition on a type name must lead to the struct's declaration");
    }
    free(resp);
    printf("PASS: test_type_name_lookup\n");
}

static void test_impl_header_lookup(void)
{
    printf("Running test_impl_header_lookup...\n");
    // Line 0: struct Box { v: int; }
    // Line 1: trait Show { fn show(self) -> int; }
    // Line 2: impl Box { fn get(self) -> int { return self.v; } }
    // Line 3: impl Show for Box { fn show(self) -> int { return self.v; } }
    const char *uri = "file:///tmp/test_impl_header.zc";
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_impl_header.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
                 "\"struct Box { v: int; }\\ntrait Show { fn show(self) -> int; }\\n"
                 "impl Box { fn get(self) -> int { return self.v; } }\\n"
                 "impl Show for Box { fn show(self) -> int { return self.v; } }\\n\"}}}");
    usleep(100000);

    // The type of `impl Box`, and the trait and the type of `impl Show for Box`.
    expect_hover_in(uri, 421, 2, 6, "struct Box");
    expect_hover_in(uri, 422, 3, 6, "trait Show");
    expect_hover_in(uri, 423, 3, 15, "struct Box");

    // Go to definition leads to the trait's declaration.
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 424, \"method\": \"textDocument/definition\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_impl_header.zc\"}, "
                 "\"position\": {\"line\": 3, \"character\": 6}}}");
    char *resp = wait_for_response(424);
    if (!resp || !strstr(resp, "\"line\":1") || !strstr(resp, "test_impl_header.zc"))
    {
        printf("Definition response: %s\n", resp ? resp : "(no response)");
        fail("Go to definition on the trait of an impl must lead to the trait's declaration");
    }
    free(resp);
    printf("PASS: test_impl_header_lookup\n");
}

static void test_unclosed_include_keeps_server_alive(void)
{
    printf("Running test_unclosed_include_keeps_server_alive...\n");
    // `include <stdio.h` without its `>`, as the line is while it is being typed, used to read
    // every token of the file into a 256 byte buffer: the server died. The file needs more
    // than 256 characters of tokens after the `<`.
    char request[2048];
    int used =
        snprintf(request, sizeof(request),
                 "{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_unclosed_include.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": \"include <stdio.h\\n");
    for (int i = 0; i < 24; i++)
    {
        used += snprintf(request + used, sizeof(request) - (size_t)used, "let value_%02d = %d;\\n",
                         i, i);
    }
    snprintf(request + used, sizeof(request) - (size_t)used, "\"}}}");
    send_request(request);
    usleep(100000);

    send_request(
        "{\"jsonrpc\": \"2.0\", \"id\": 601, \"method\": \"textDocument/hover\", "
        "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_unclosed_include.zc\"}, "
        "\"position\": {\"line\": 2, \"character\": 5}}}");
    char *resp = wait_for_response(601);
    if (!resp)
    {
        fail("The server must still answer after a document with an unclosed include path");
    }
    free(resp);
    printf("PASS: test_unclosed_include_keeps_server_alive\n");
}

static void test_position_off_the_line_keeps_server_alive(void)
{
    printf("Running test_position_off_the_line_keeps_server_alive...\n");
    // A hover read the word at the column of the request without looking at the length of the
    // line: a column far past its end, or below zero, read outside the text and the server died.
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_position_off_line.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
                 "\"fn main() {\\n    let x = 1;\\n}\\n\"}}}");
    usleep(100000);

    const char *requests[] = {"textDocument/hover", "textDocument/hover",
                              "textDocument/signatureHelp", "textDocument/signatureHelp"};
    const int columns[] = {1073741824, -1073741824, 1073741824, -1073741824};
    for (int i = 0; i < 4; i++)
    {
        char request[512];
        snprintf(request, sizeof(request),
                 "{\"jsonrpc\": \"2.0\", \"id\": %d, \"method\": \"%s\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_position_off_line.zc\"}, "
                 "\"position\": {\"line\": 1, \"character\": %d}}}",
                 611 + i, requests[i], columns[i]);
        send_request(request);
        char *resp = wait_for_response(611 + i);
        if (!resp)
        {
            printf("%s at character %d\n", requests[i], columns[i]);
            fail("The server must answer a position off the line");
        }
        free(resp);
    }
    printf("PASS: test_position_off_the_line_keeps_server_alive\n");
}

static void test_unfinished_import_keeps_server_alive(void)
{
    printf("Running test_unfinished_import_keeps_server_alive...\n");
    // `import { Vector as` at the end of the text, as it is while it is being typed: the error
    // path freed the aliases of every name read, but the one being read has none yet, and the
    // list was read past its end (the server died).
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_unfinished_import.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
                 "\"import { Vector as\"}}}");
    usleep(100000);
    send_request(
        "{\"jsonrpc\": \"2.0\", \"id\": 621, \"method\": \"textDocument/documentSymbol\", "
        "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_unfinished_import.zc\"}}}");
    char *resp = wait_for_response(621);
    if (!resp)
    {
        fail("The server must still answer after a document with an unfinished import");
    }
    free(resp);
    printf("PASS: test_unfinished_import_keeps_server_alive\n");
}

static void test_unclosed_vector_literal_keeps_server_alive(void)
{
    printf("Running test_unclosed_vector_literal_keeps_server_alive...\n");
    // `V4{1.0, 2.0` at the end of the text, with `V4` a `@vector` struct: the loop over its
    // values waited for a `}` and did not stop at the end of the file (the server hung).
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_unclosed_vector.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
                 "\"@vector(4)\\nstruct V4 { v: float; }\\ndef G = V4{1.0, 2.0\"}}}");
    usleep(100000);
    send_request(
        "{\"jsonrpc\": \"2.0\", \"id\": 631, \"method\": \"textDocument/documentSymbol\", "
        "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_unclosed_vector.zc\"}}}");
    char *resp = wait_for_response(631);
    if (!resp)
    {
        fail("The server must still answer after a document with an unclosed vector literal");
    }
    free(resp);
    printf("PASS: test_unclosed_vector_literal_keeps_server_alive\n");
}

static void test_sizeof_unclosed_generic_keeps_server_alive(void)
{
    printf("Running test_sizeof_unclosed_generic_keeps_server_alive...\n");
    // `sizeof(Pair<int(1))`, a `<` not closed before `(` as while it is typed: the type is an
    // error, `sizeof` gave no node, and the `(` after it was read as a call of that missing node
    // (the server died). The same for `typeof` used as a value.
    const char *texts[] = {"fn main() {\\n    let s = sizeof(Pair<int(1));\\n}",
                           "fn main() {\\n    let t = typeof(Pair<int(1));\\n}"};
    for (int i = 0; i < 2; i++)
    {
        char req[512];
        snprintf(req, sizeof(req),
                 "{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_sizeof_unclosed_%d.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": \"%s\"}}}",
                 i, texts[i]);
        send_request(req);
        usleep(100000);
        snprintf(req, sizeof(req),
                 "{\"jsonrpc\": \"2.0\", \"id\": %d, \"method\": \"textDocument/documentSymbol\", "
                 "\"params\": {\"textDocument\": {\"uri\": "
                 "\"file:///tmp/test_sizeof_unclosed_%d.zc\"}}}",
                 641 + i, i);
        send_request(req);
        char *resp = wait_for_response(641 + i);
        if (!resp)
        {
            fail("The server must still answer after a sizeof or typeof of an unclosed generic");
        }
        free(resp);
    }
    printf("PASS: test_sizeof_unclosed_generic_keeps_server_alive\n");
}

static void test_generic_impls_keep_server_alive(void)
{
    printf("Running test_generic_impls_keep_server_alive...\n");
    // `impl<T> A for Cell<T>` names `T` twice. The count of generic parameters in scope went
    // below zero, and the methods of `impl B for Cell` read it as a length: the server died.
    // Line 0: trait A { fn a(self) -> int; }
    // Line 1: trait B { fn b(self) -> int; }
    // Line 2: struct Cell<T> { v: T; }
    // Line 3: impl<T> A for Cell<T> { fn a(self) -> int { return 1; } }
    // Line 4: impl B for Cell { fn b(self) -> int { return 2; } }
    const char *uri = "file:///tmp/test_generic_impls.zc";
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_generic_impls.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
                 "\"trait A { fn a(self) -> int; }\\ntrait B { fn b(self) -> int; }\\nstruct "
                 "Cell<T> { v: T; }\\nimpl<T> A for Cell<T> { fn a(self) -> int { return 1; } "
                 "}\\nimpl B for Cell { fn b(self) -> int { return 2; } }\\n\"}}}");
    usleep(100000);
    expect_hover_in(uri, 501, 2, 8, "struct Cell");
    printf("PASS: test_generic_impls_keep_server_alive\n");
}

static void test_definition_partial_code(void)
{
    printf("Running test_definition_partial_code...\n");
    // Incomplete call: "foo(" without closing paren or args.
    // This creates a NODE_EXPR_CALL with NULL callee.
    int fd = open("/tmp/test_partial_def.zc", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0)
    {
        const char *code = "fn main() {\n    foo(\n}";
        write(fd, code, strlen(code));
        close(fd);
    }

    send_request(
        "{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
        "{\"textDocument\": {\"uri\": \"file:///tmp/test_partial_def.zc\", \"languageId\": "
        "\"zenc\", \"version\": 1, \"text\": \"fn main() {\\n    foo(\\n}\"}}}");
    usleep(100000);

    // Request definition at line 1, character 5 (on "foo")
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 100, \"method\": \"textDocument/definition\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_partial_def.zc\"}, "
                 "\"position\": {\"line\": 1, \"character\": 5}}}");

    char *resp = wait_for_response(100);
    if (!resp)
    {
        printf("WARN: No response for partial definition (no crash = good).\n");
        return;
    }
    printf("PASS: test_definition_partial_code (no crash)\n");
    free(resp);
}

static void test_references_partial_code(void)
{
    printf("Running test_references_partial_code...\n");
    // Same partial code as above — references on incomplete call
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 101, \"method\": \"textDocument/references\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_partial_def.zc\"}, "
                 "\"position\": {\"line\": 1, \"character\": 5}, "
                 "\"context\": {\"includeDeclaration\": true}}}");

    char *resp = wait_for_response(101);
    if (!resp)
    {
        printf("WARN: No response for partial references (no crash = good).\n");
        return;
    }
    printf("PASS: test_references_partial_code (no crash)\n");
    free(resp);
}

static void test_request_unopened_file(void)
{
    printf("Running test_request_unopened_file...\n");
    // Hover on a URI that was never didOpen'd — tests null-pointer guards. The answer is null.
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 102, \"method\": \"textDocument/hover\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_nonexistent.zc\"}, "
                 "\"position\": {\"line\": 0, \"character\": 0}}}");
    char *unknown = wait_for_response(102);
    if (!unknown || !strstr(unknown, "\"result\":null"))
    {
        printf("Hover on a file never opened answered: %s\n", unknown ? unknown : "(nothing)");
        fail("A request on a file the server does not know is answered with null");
    }
    free(unknown);

    // Hover on a known file to verify server is still alive
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 103, \"method\": \"textDocument/hover\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_lsp.zc\"}, "
                 "\"position\": {\"line\": 0, \"character\": 5}}}");

    char *resp = wait_for_response(103);
    if (resp && strstr(resp, "contents"))
    {
        printf("PASS: test_request_unopened_file (server alive)\n");
    }
    else
    {
        printf("WARN: test_request_unopened_file: %s\n", resp ? resp : "no response");
    }
    free(resp);
}

// Sends `request` (with id `id`) and waits for its response; returns 1 if it arrives, 0 if not.
// A request the server does not answer would keep wait_for_response waiting forever, so a
// request that is always answered goes right after it, and the wait ends with that one.
static int send_and_wait_for_response(const char *request, int id)
{
    send_request(request);
    int sentinel = id + 1000;
    char check[160];
    snprintf(check, sizeof(check),
             "{\"jsonrpc\": \"2.0\", \"id\": %d, \"method\": \"workspace/symbol\", "
             "\"params\": {\"query\": \"\"}}",
             sentinel);
    send_request(check);
    int answered = 0;
    for (int i = 0; i < 500; i++)
    {
        char *msg = read_message();
        if (!msg)
        {
            break;
        }
        cJSON *json = cJSON_Parse(msg);
        free(msg);
        const cJSON *got = json ? cJSON_GetObjectItem(json, "id") : NULL;
        int got_id = cJSON_IsNumber(got) ? got->valueint : -1;
        cJSON_Delete(json);
        if (got_id == id)
        {
            answered = 1;
        }
        else if (got_id == sentinel)
        {
            break;
        }
    }
    return answered;
}

static void test_every_request_answered(void)
{
    printf("Running test_every_request_answered...\n");
    // On a file the server does not know, and with parameters missing: the client waits for
    // an answer to each request, so each gets one.
    const char *methods[] = {"textDocument/definition",
                             "textDocument/declaration",
                             "textDocument/hover",
                             "textDocument/completion",
                             "textDocument/documentSymbol",
                             "textDocument/references",
                             "textDocument/signatureHelp",
                             "textDocument/rename",
                             "textDocument/semanticTokens/full",
                             "textDocument/formatting"};
    int id = 1101;
    for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++, id++)
    {
        char request[512];
        snprintf(request, sizeof(request),
                 "{\"jsonrpc\": \"2.0\", \"id\": %d, \"method\": \"%s\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/never_opened.zc\"}, "
                 "\"position\": {\"line\": 0, \"character\": 0}, "
                 "\"newName\": \"other\", \"context\": {\"diagnostics\": []}}}",
                 id, methods[i]);
        if (!send_and_wait_for_response(request, id))
        {
            printf("No answer to %s on a file the server does not know\n", methods[i]);
            fail("Every request gets an answer");
        }
    }
    for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++, id++)
    {
        char request[256];
        snprintf(request, sizeof(request),
                 "{\"jsonrpc\": \"2.0\", \"id\": %d, \"method\": \"%s\", \"params\": {}}", id,
                 methods[i]);
        if (!send_and_wait_for_response(request, id))
        {
            printf("No answer to %s without its parameters\n", methods[i]);
            fail("Every request gets an answer");
        }
    }
    printf("PASS: test_every_request_answered\n");
}

static void test_empty_source(void)
{
    printf("Running test_empty_source...\n");
    int fd = open("/tmp/test_empty.zc", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0)
    {
        write(fd, "", 0);
        close(fd);
    }

    // Open empty file
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_empty.zc\", \"languageId\": "
                 "\"zenc\", \"version\": 1, \"text\": \"\"}}}");
    usleep(100000);

    // Hover on empty file — should not crash
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 103, \"method\": \"textDocument/hover\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_empty.zc\"}, "
                 "\"position\": {\"line\": 0, \"character\": 0}}}");

    char *resp = wait_for_response(103);
    if (resp)
    {
        printf("PASS: test_empty_source (hover on empty file)\n");
        free(resp);
    }
    else
    {
        printf("WARN: No response for empty source hover.\n");
    }

    // Completion on empty file
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 104, \"method\": \"textDocument/completion\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_empty.zc\"}, "
                 "\"position\": {\"line\": 0, \"character\": 0}}}");

    char *resp2 = wait_for_response(104);
    if (resp2)
    {
        printf("PASS: test_empty_source (completion on empty file)\n");
        free(resp2);
    }
    else
    {
        printf("WARN: No response for empty source completion.\n");
    }
}

static void test_did_change(void)
{
    printf("Running test_did_change...\n");
    // Open a file, then send didChange with modified content
    int fd = open("/tmp/test_change.zc", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0)
    {
        const char *code = "fn original() {}\nfn main() { original(); }";
        write(fd, code, strlen(code));
        close(fd);
    }

    send_request(
        "{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
        "{\"textDocument\": {\"uri\": \"file:///tmp/test_change.zc\", \"languageId\": "
        "\"zenc\", \"version\": 1, \"text\": \"fn original() {}\\nfn main() { original(); }\"}}}");
    usleep(100000);

    // Change: rename "original" to "updated"
    send_request(
        "{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didChange\", \"params\": "
        "{\"textDocument\": {\"uri\": \"file:///tmp/test_change.zc\", \"version\": 2}, "
        "\"contentChanges\": [{\"text\": \"fn updated() {}\\nfn main() { updated(); }\"}]}}}");
    usleep(100000);

    // Hover on "updated" should work after didChange
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 105, \"method\": \"textDocument/hover\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_change.zc\"}, "
                 "\"position\": {\"line\": 0, \"character\": 5}}}");

    char *resp = wait_for_response(105);
    if (resp && strstr(resp, "contents"))
    {
        printf("PASS: test_did_change (hover works after change)\n");
    }
    else
    {
        printf("WARN: test_did_change: %s\n", resp ? resp : "no response");
    }
    free(resp);

    // Verify definition on "updated()" function (line 0, character 3)
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 106, \"method\": \"textDocument/definition\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_change.zc\"}, "
                 "\"position\": {\"line\": 0, \"character\": 5}}}");

    char *resp2 = wait_for_response(106);
    if (resp2 && strstr(resp2, "\"line\":0"))
    {
        printf("PASS: test_did_change (definition works after change)\n");
    }
    else
    {
        printf("WARN: test_did_change definition: %s\n", resp2 ? resp2 : "no response");
    }
    free(resp2);
}

// Reads messages until the diagnostics published for the file named `file_name`, and returns them.
static char *wait_for_diagnostics(const char *file_name)
{
    for (int i = 0; i < 50; i++)
    {
        char *msg = read_message();
        if (!msg)
        {
            return NULL;
        }
        if (strstr(msg, "publishDiagnostics") && strstr(msg, file_name))
        {
            return msg;
        }
        free(msg);
    }
    return NULL;
}

static void test_match_arm_without_arrow(void)
{
    printf("Running test_match_arm_without_arrow...\n");
    // An arm without its `=>` is reported, and the match goes on with the next arm: the second
    // arm without `=>` is reported too. The recovery came after a `return` and never ran: the
    // parse went on inside the arm, and gave "Variable '2' requires a type or initializer".
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_match_arrow.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
                 "\"fn a(x: int) -> int {\\n    return match x {\\n        1 2,\\n        2 => 5,\\n"
                 "        3 4,\\n        _ => 3\\n    };\\n}\\n\"}}}");
    char *diagnostics = wait_for_diagnostics("/test_match_arrow.zc");
    const char *first = diagnostics ? strstr(diagnostics, "Expected => after match pattern") : NULL;
    if (!first || !strstr(first + 1, "Expected => after match pattern") ||
        strstr(diagnostics, "requires a type or initializer"))
    {
        printf("%s\n", diagnostics ? diagnostics : "(no diagnostics)");
        fail("Each match arm without '=>' must be reported, and nothing else");
    }
    free(diagnostics);
    printf("PASS: test_match_arm_without_arrow\n");
}

static void test_type_errors_keep_recursion_depth(void)
{
    printf("Running test_type_errors_keep_recursion_depth...\n");
    // Each edit with a type error used to leave the parser's recursion depth one level higher,
    // and the server keeps its parser context for the session: after MAX_RECURSION_DEPTH
    // (1024) of them, every type failed with "Recursion limit exceeded", even in valid code.
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_recursion.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, "
                 "\"text\": \"fn f(x: (int int)) {}\\n\"}}}");
    free(wait_for_diagnostics("/test_recursion.zc"));

    char request[512];
    for (int version = 2; version < 1102; version++)
    {
        snprintf(
            request, sizeof(request),
            "{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didChange\", \"params\": "
            "{\"textDocument\": {\"uri\": \"file:///tmp/test_recursion.zc\", "
            "\"version\": %d}, \"contentChanges\": [{\"text\": \"fn f(x: (int int)) {}\\n\"}]}}",
            version);
        send_request(request);
        // Read each answer, or the server blocks once the pipe is full
        free(wait_for_diagnostics("/test_recursion.zc"));
    }

    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didChange\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_recursion.zc\", "
                 "\"version\": 2000}, \"contentChanges\": "
                 "[{\"text\": \"fn g(x: int) -> int {\\n    return x;\\n}\\n\"}]}}");
    char *diagnostics = wait_for_diagnostics("/test_recursion.zc");
    if (!diagnostics || strstr(diagnostics, "Recursion limit exceeded"))
    {
        fail("Valid code reported 'Recursion limit exceeded' after many type errors");
    }
    free(diagnostics);
    printf("PASS: test_type_errors_keep_recursion_depth\n");
}

static void test_completion_prefix(void)
{
    printf("Running test_completion_prefix...\n");
    int fd = open("/tmp/test_prefix.zc", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0)
    {
        // Typing 'pr' should filter completions to print/printf/println (the first and the
        // last are functions of std/io.zc)
        const char *code = "import \"std/io.zc\"\nfn main() { pr }";
        write(fd, code, strlen(code));
        close(fd);
    }

    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_prefix.zc\", \"languageId\": "
                 "\"zenc\", \"version\": 1, \"text\": \"import \\\"std/io.zc\\\"\\nfn main() { pr "
                 "}\"}}}");
    usleep(100000);

    // Request completion at line 1, character 14 (cursor after 'pr', before ' }')
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 110, \"method\": \"textDocument/completion\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_prefix.zc\"}, "
                 "\"position\": {\"line\": 1, \"character\": 14}}}");

    char *resp = wait_for_response(110);
    if (!resp)
    {
        printf("WARN: No response for prefix completion.\n");
        return;
    }

    // Should include print/printf/println
    int ok = (strstr(resp, "\"label\":\"print\"") != NULL &&
              strstr(resp, "\"label\":\"printf\"") != NULL &&
              strstr(resp, "\"label\":\"println\"") != NULL);
    // Should NOT include keywords not matching 'pr' prefix (e.g. 'malloc')
    int clean = (strstr(resp, "\"label\":\"malloc\"") == NULL);

    if (ok && clean)
    {
        printf("PASS: test_completion_prefix (print/printf/println filtered, no extras)\n");
    }
    else
    {
        if (!ok)
        {
            printf("WARN: test_completion_prefix (missing print/printf/println): %s\n", resp);
        }
        if (!clean)
        {
            printf("WARN: test_completion_prefix (unexpected extras in result)\n");
        }
    }
    free(resp);
}

static void on_unanswered_request(int signal_number)
{
    (void)signal_number;
    const char message[] = "TEST FAIL: no answer to an unknown request\n";
    write(STDERR_FILENO, message, sizeof(message) - 1);
    _exit(1);
}

static void test_unknown_method(void)
{
    printf("Running test_unknown_method...\n");
    // An unknown notification gets no answer; the unknown request after it gets an error
    // instead of leaving the client waiting (the alarm turns a hang into a failure).
    signal(SIGALRM, on_unanswered_request);
    alarm(5);
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"$/unknownNotification\", \"params\": {}}");
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 900, \"method\": \"textDocument/unknownRequest\", "
                 "\"params\": {}}");
    char *response = wait_for_response(900);
    alarm(0);
    if (!response || !strstr(response, "-32601"))
    {
        fail("An unknown request must get a MethodNotFound error");
    }
    free(response);
    printf("PASS: test_unknown_method\n");
}

static void test_string_id(void)
{
    printf("Running test_string_id...\n");
    // A response carries the id of its request as the client sent it: a string stays a string
    // (it used to come back as 0, and the alarm turns waiting for it into a failure).
    signal(SIGALRM, on_unanswered_request);
    alarm(5);
    send_request("{\"jsonrpc\": \"2.0\", \"id\": \"4242\", \"method\": \"workspace/symbol\", "
                 "\"params\": {\"query\": \"\"}}");
    char *response = wait_for_response(4242);
    alarm(0);
    if (!response || !strstr(response, "\"id\":\"4242\""))
    {
        fail("A string id must come back as the same string");
    }
    free(response);
    printf("PASS: test_string_id\n");
}

static void test_declaration(void)
{
    printf("Running test_declaration...\n");
    // test_definition opened /tmp/test_def.zc, where `target()` on line 2 is defined on line 0.
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 61, \"method\": \"textDocument/declaration\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_def.zc\"}, "
                 "\"position\": {\"line\": 2, \"character\": 6}}}");
    char *resp = wait_for_response(61);
    if (!resp || !strstr(resp, "\"line\":0"))
    {
        fail("Go to declaration must find target() on line 0");
    }
    free(resp);
    printf("PASS: test_declaration\n");
}

// The symbols named like `query` must include `expected` with that kind (and container).
static void expect_workspace_symbol(int id, const char *query, const char *expected, int kind,
                                    const char *container)
{
    char json[256];
    snprintf(json, sizeof(json),
             "{\"jsonrpc\": \"2.0\", \"id\": %d, \"method\": \"workspace/symbol\", "
             "\"params\": {\"query\": \"%s\"}}",
             id, query);
    send_request(json);
    char *response = wait_for_response(id);
    cJSON *parsed = response ? cJSON_Parse(response) : NULL;
    free(response);
    cJSON *results = cJSON_GetObjectItem(parsed, "result");
    int found = 0;
    for (int i = 0; i < cJSON_GetArraySize(results); i++)
    {
        cJSON *item = cJSON_GetArrayItem(results, i);
        cJSON *name = cJSON_GetObjectItem(item, "name");
        cJSON *item_kind = cJSON_GetObjectItem(item, "kind");
        cJSON *item_container = cJSON_GetObjectItem(item, "containerName");
        cJSON *uri = cJSON_GetObjectItem(cJSON_GetObjectItem(item, "location"), "uri");
        if (cJSON_IsString(name) && strcmp(name->valuestring, expected) == 0 &&
            cJSON_IsNumber(item_kind) && item_kind->valueint == kind && cJSON_IsString(uri) &&
            strstr(uri->valuestring, "test_ws_symbol.zc") &&
            (!container || (cJSON_IsString(item_container) &&
                            strcmp(item_container->valuestring, container) == 0)))
        {
            found = 1;
        }
    }
    if (!found)
    {
        printf("workspace/symbol '%s' without %s: %s\n", query, expected,
               results ? cJSON_PrintUnformatted(results) : "no result");
        fail("Missing workspace symbol");
    }
    cJSON_Delete(parsed);
}

static void test_workspace_symbol(void)
{
    printf("Running test_workspace_symbol...\n");
    const char *code = "struct WsShape {\n"
                       "    w: int;\n"
                       "}\n"
                       "\n"
                       "impl WsShape {\n"
                       "    fn ws_area(self) -> int {\n"
                       "        return self.w;\n"
                       "    }\n"
                       "}\n"
                       "\n"
                       "trait WsDrawable {\n"
                       "    fn ws_draw(self);\n"
                       "}\n"
                       "\n"
                       "fn ws_symbol_target() -> int {\n"
                       "    return 1;\n"
                       "}\n";
    int fd = open("/tmp/test_ws_symbol.zc", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0)
    {
        write(fd, code, strlen(code));
        close(fd);
    }
    cJSON *message = cJSON_CreateObject();
    cJSON_AddStringToObject(message, "jsonrpc", "2.0");
    cJSON_AddStringToObject(message, "method", "textDocument/didOpen");
    cJSON *document =
        cJSON_AddObjectToObject(cJSON_AddObjectToObject(message, "params"), "textDocument");
    cJSON_AddStringToObject(document, "uri", "file:///tmp/test_ws_symbol.zc");
    cJSON_AddStringToObject(document, "languageId", "zenc");
    cJSON_AddNumberToObject(document, "version", 1);
    cJSON_AddStringToObject(document, "text", code);
    char *json = cJSON_PrintUnformatted(message);
    send_request(json);
    free(json);
    cJSON_Delete(message);

    expect_workspace_symbol(910, "ws_symbol", "ws_symbol_target", 12, NULL);
    expect_workspace_symbol(911, "WSSHAPE", "WsShape", 23, NULL);
    expect_workspace_symbol(912, "wsarea", "ws_area", 6, "WsShape");
    expect_workspace_symbol(913, "drawable", "WsDrawable", 11, NULL);
    printf("PASS: test_workspace_symbol\n");
}

// Two open files declare the same enum, one with a payload on a variant and one without.
// The server keeps one function registry for every file, so the second file's
// `Tint::Shade()` finds the other file's one-argument constructor: it has to report a
// missing argument, not read a default that does not exist.
static void test_variant_constructor_from_other_file(void)
{
    printf("Running test_variant_constructor_from_other_file...\n");
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_tint_payload.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, "
                 "\"text\": \"enum Tint { Plain, Shade(int) }\\n\"}}}");
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_tint_plain.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, "
                 "\"text\": \"enum Tint { Plain, Shade }\\nfn tint_use() {\\n"
                 "    let t = Tint::Shade();\\n}\\n\"}}}");
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 920, \"method\": \"textDocument/documentSymbol\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_tint_plain.zc\"}}}");
    char *response = wait_for_response(920);
    if (!response || !strstr(response, "tint_use"))
    {
        printf("Response: %s\n", response ? response : "(none)");
        fail("The server did not survive a variant constructor declared in another file");
    }
    free(response);
    printf("PASS: test_variant_constructor_from_other_file\n");
}

// The name of the first symbol of /tmp/test_close.zc, as the server knows it.
static char *first_symbol(int id, const char *path)
{
    char json[512];
    snprintf(json, sizeof(json),
             "{\"jsonrpc\": \"2.0\", \"id\": %d, \"method\": \"textDocument/documentSymbol\", "
             "\"params\": {\"textDocument\": {\"uri\": \"file://%s\"}}}",
             id, path);
    send_request(json);
    char *response = wait_for_response(id);
    cJSON *parsed = response ? cJSON_Parse(response) : NULL;
    free(response);
    cJSON *name =
        cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(parsed, "result"), 0), "name");
    char *copy = cJSON_IsString(name) ? strdup(name->valuestring) : strdup("(none)");
    cJSON_Delete(parsed);
    return copy;
}

static void on_missing_diagnostics(int signal_number)
{
    (void)signal_number;
    const char message[] = "TEST FAIL: no diagnostics after closing a document\n";
    write(STDERR_FILENO, message, sizeof(message) - 1);
    _exit(1);
}

static void test_did_close(void)
{
    printf("Running test_did_close...\n");
    // On disk the file has one function; the client opens it with unsaved changes (and an
    // error, so that its diagnostics are not empty).
    int fd = open("/tmp/test_close.zc", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0)
    {
        const char *code = "fn disk_version() {}\n";
        write(fd, code, strlen(code));
        close(fd);
    }
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_close.zc\", \"languageId\": "
                 "\"zenc\", \"version\": 1, \"text\": \"fn memory_version() {}\\nfn broken() { "
                 "let x: int = ; }\\n\"}}}");
    char *symbol = first_symbol(950, "/tmp/test_close.zc");
    if (strcmp(symbol, "memory_version") != 0)
    {
        printf("Open document: first symbol %s\n", symbol);
        fail("The open document must be the client's version");
    }
    free(symbol);

    // Closing it clears its diagnostics (the alarm turns a missing message into a failure)...
    signal(SIGALRM, on_missing_diagnostics);
    alarm(5);
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didClose\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_close.zc\"}}}");
    int cleared = 0;
    while (!cleared)
    {
        char *message = read_message();
        if (!message)
        {
            break;
        }
        cleared = strstr(message, "publishDiagnostics") && strstr(message, "test_close.zc") &&
                  strstr(message, "\"diagnostics\":[]");
        free(message);
    }
    alarm(0);
    if (!cleared)
    {
        fail("Closing a document must clear its diagnostics");
    }

    // ...and the server goes back to the file on disk.
    symbol = first_symbol(951, "/tmp/test_close.zc");
    if (strcmp(symbol, "disk_version") != 0)
    {
        printf("Closed document: first symbol %s\n", symbol);
        fail("A closed document must go back to its contents on disk");
    }
    free(symbol);
    printf("PASS: test_did_close\n");
}

/* --- C headers: hover and go to definition --- */

#define C_TEST_DIR "/tmp/zc_lsp_c"

static void write_file(const char *path, const char *content)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, content, strlen(content)) != (ssize_t)strlen(content))
    {
        fail("Could not write a test file");
    }
    close(fd);
}

// Writes `path` and opens it in the server.
static void open_document(const char *path, const char *text)
{
    write_file(path, text);
    char uri[512];
    snprintf(uri, sizeof(uri), "file://%s", path);

    cJSON *message = cJSON_CreateObject();
    cJSON_AddStringToObject(message, "jsonrpc", "2.0");
    cJSON_AddStringToObject(message, "method", "textDocument/didOpen");
    cJSON *params = cJSON_AddObjectToObject(message, "params");
    cJSON *document = cJSON_AddObjectToObject(params, "textDocument");
    cJSON_AddStringToObject(document, "uri", uri);
    cJSON_AddStringToObject(document, "languageId", "zenc");
    cJSON_AddNumberToObject(document, "version", 1);
    cJSON_AddStringToObject(document, "text", text);
    char *json = cJSON_PrintUnformatted(message);
    send_request(json);
    free(json);
    cJSON_Delete(message);
}

// Sends the new text of an open document, as an editor does on every edit, without saving it.
static void change_document(const char *path, int version, const char *text)
{
    char uri[512];
    snprintf(uri, sizeof(uri), "file://%s", path);

    cJSON *message = cJSON_CreateObject();
    cJSON_AddStringToObject(message, "jsonrpc", "2.0");
    cJSON_AddStringToObject(message, "method", "textDocument/didChange");
    cJSON *params = cJSON_AddObjectToObject(message, "params");
    cJSON *document = cJSON_AddObjectToObject(params, "textDocument");
    cJSON_AddStringToObject(document, "uri", uri);
    cJSON_AddNumberToObject(document, "version", version);
    cJSON *change = cJSON_CreateObject();
    cJSON_AddStringToObject(change, "text", text);
    cJSON_AddItemToArray(cJSON_AddArrayToObject(params, "contentChanges"), change);
    char *json = cJSON_PrintUnformatted(message);
    send_request(json);
    free(json);
    cJSON_Delete(message);
}

// Sends a position request and returns the whole response; the caller deletes it.
static cJSON *position_request(int id, const char *method, const char *path, int line,
                               int character)
{
    char json[1024];
    snprintf(json, sizeof(json),
             "{\"jsonrpc\": \"2.0\", \"id\": %d, \"method\": \"%s\", \"params\": "
             "{\"textDocument\": {\"uri\": \"file://%s\"}, \"position\": {\"line\": %d, "
             "\"character\": %d}}}",
             id, method, path, line, character);
    send_request(json);
    char *response = wait_for_response(id);
    if (!response)
    {
        fail("No response for a position request");
    }
    cJSON *parsed = cJSON_Parse(response);
    free(response);
    if (!parsed)
    {
        fail("Unparsable response for a position request");
    }
    return parsed;
}

// Go to definition at (line, character) must land on a single location in a file ending with
// `file_suffix`, at `expected_line`; with a NULL `file_suffix`, it must find nothing.
static void expect_definition(int id, const char *what, const char *path, int line, int character,
                              const char *file_suffix, int expected_line)
{
    cJSON *response = position_request(id, "textDocument/definition", path, line, character);
    cJSON *result = cJSON_GetObjectItem(response, "result");
    if (!file_suffix)
    {
        if (result && !cJSON_IsNull(result) &&
            !(cJSON_IsArray(result) && cJSON_GetArraySize(result) == 0))
        {
            printf("Unexpected definition for %s: %s\n", what, cJSON_PrintUnformatted(result));
            fail("A missing C symbol has a definition");
        }
        cJSON_Delete(response);
        return;
    }

    if (cJSON_IsArray(result) && cJSON_GetArraySize(result) != 1)
    {
        printf("%s: %d locations\n", what, cJSON_GetArraySize(result));
        fail("Expected exactly one location");
    }
    cJSON *location = cJSON_IsArray(result) ? cJSON_GetArrayItem(result, 0) : result;
    cJSON *uri = location ? cJSON_GetObjectItem(location, "uri") : NULL;
    cJSON *start =
        location ? cJSON_GetObjectItem(cJSON_GetObjectItem(location, "range"), "start") : NULL;
    cJSON *start_line = start ? cJSON_GetObjectItem(start, "line") : NULL;
    size_t uri_length = cJSON_IsString(uri) ? strlen(uri->valuestring) : 0;
    size_t suffix_length = strlen(file_suffix);
    if (!cJSON_IsString(uri) || uri_length < suffix_length ||
        strcmp(uri->valuestring + uri_length - suffix_length, file_suffix) != 0 ||
        !cJSON_IsNumber(start_line) || start_line->valueint != expected_line)
    {
        printf("%s: expected %s:%d, got %s\n", what, file_suffix, expected_line,
               result ? cJSON_PrintUnformatted(result) : "nothing");
        fail("Wrong definition for a C symbol");
    }
    cJSON_Delete(response);
}

// The hover at (line, character) must contain `expected`.
static void expect_hover(int id, const char *what, const char *path, int line, int character,
                         const char *expected)
{
    cJSON *response = position_request(id, "textDocument/hover", path, line, character);
    cJSON *contents = cJSON_GetObjectItem(cJSON_GetObjectItem(response, "result"), "contents");
    cJSON *value = contents ? cJSON_GetObjectItem(contents, "value") : NULL;
    if (!cJSON_IsString(value) || !strstr(value->valuestring, expected))
    {
        printf("%s: hover without '%s': %s\n", what, expected,
               cJSON_IsString(value) ? value->valuestring : "nothing");
        fail("Wrong hover for a C symbol");
    }
    cJSON_Delete(response);
}

static void write_c_header_fixtures(void)
{
    mkdir(C_TEST_DIR, 0755);
    mkdir(C_TEST_DIR "/include", 0755);
    mkdir(C_TEST_DIR "/include_mod", 0755);
    write_file(C_TEST_DIR "/include/fake.h", "#ifndef FAKE_H\n"
                                             "#define FAKE_H\n"
                                             "#define FAKE_LIMIT 8 // Upper bound\n"
                                             "/* Adds two numbers. */\n"
                                             "int fake_add(int a,\n"
                                             "             int b);\n"
                                             "typedef struct FakePoint\n"
                                             "{\n"
                                             "    int x;\n"
                                             "} FakePoint;\n"
                                             "typedef enum { FAKE_ON = 1, FAKE_OFF } FakeMode;\n"
                                             "_FAKE_MACRO()\n"
                                             "int fake_after_macro(void);\n"
                                             "#include \"fake_nested.h\"\n"
                                             "#endif\n");
    write_file(C_TEST_DIR "/include/fake_nested.h", "int fake_nested(void); // nested\n");
    write_file(C_TEST_DIR "/include/fields.h", "typedef struct Inner\n"
                                               "{\n"
                                               "    float u, v;\n"
                                               "} Inner;\n"
                                               "typedef struct Shape\n"
                                               "{\n"
                                               "    unsigned char r; // red, in 0..255\n"
                                               "    char *name, buffer[16];\n"
                                               "    unsigned int flag : 1;\n"
                                               "    void (*callback)(int code);\n"
                                               "    union /* no name */\n"
                                               "    {\n"
                                               "        int as_int;\n"
                                               "        float as_float;\n"
                                               "    };\n"
                                               "    struct\n"
                                               "    {\n"
                                               "        int depth;\n"
                                               "    } nested;\n"
                                               "#ifdef SHAPE_EXTRA\n"
                                               "    int extra;\n"
                                               "#endif\n"
                                               "    Inner inner;\n"
                                               "} Shape;\n"
                                               "typedef Shape Figure;\n");
    write_file(C_TEST_DIR "/include_mod/modonly.h", "int mod_function(void); // from the module\n");
}

static void test_c_header_symbols(void)
{
    printf("Running test_c_header_symbols...\n");
    write_c_header_fixtures();
    const char *main_path = C_TEST_DIR "/main.zc";
    open_document(main_path, "//> include: " C_TEST_DIR "/include\n"
                             "import \"fake.h\" as fk;\n"
                             "\n"
                             "fn main() {\n"
                             "    fk::fake_add(1, 2);\n"
                             "    let p: fk::FakePoint;\n"
                             "    let m = fk::FAKE_ON;\n"
                             "    let n = fk::fake_nested();\n"
                             "    let a = fk::fake_after_macro();\n"
                             "    let l = fk::FAKE_LIMIT;\n"
                             "    let z = fk::fake_missing();\n"
                             "}\n");

    expect_definition(800, "multi-line prototype", main_path, 4, 10, "/include/fake.h", 4);
    expect_definition(801, "typedef struct", main_path, 5, 17, "/include/fake.h", 6);
    expect_definition(802, "enum value", main_path, 6, 18, "/include/fake.h", 10);
    expect_definition(803, "nested include", main_path, 7, 18, "/include/fake_nested.h", 0);
    expect_definition(804, "after a macro call", main_path, 8, 18, "/include/fake.h", 12);
    expect_definition(805, "#define", main_path, 9, 18, "/include/fake.h", 2);
    expect_definition(806, "missing symbol", main_path, 10, 18, NULL, 0);
    expect_hover(807, "prototype", main_path, 4, 10, "int fake_add(int a,");
    expect_hover(808, "leading comment", main_path, 4, 10, "Adds two numbers.");
    expect_hover(809, "trailing comment", main_path, 9, 18, "Upper bound");
    printf("PASS: test_c_header_symbols\n");

    expect_definition(810, "alias", main_path, 4, 5, "/main.zc", 1);
    expect_hover(811, "alias", main_path, 4, 5, "alias of the C header `fake.h`");
    expect_definition(812, "header name", main_path, 1, 10, "/include/fake.h", 0);

    // The hover highlights the whole header name, which a client splits at the dot.
    cJSON *response = position_request(813, "textDocument/hover", main_path, 1, 10);
    cJSON *range = cJSON_GetObjectItem(cJSON_GetObjectItem(response, "result"), "range");
    cJSON *start = cJSON_GetObjectItem(cJSON_GetObjectItem(range, "start"), "character");
    cJSON *end = cJSON_GetObjectItem(cJSON_GetObjectItem(range, "end"), "character");
    if (!cJSON_IsNumber(start) || !cJSON_IsNumber(end) || start->valueint != 8 ||
        end->valueint != 14)
    {
        fail("The hover on a header name must cover the whole name");
    }
    cJSON_Delete(response);
    printf("PASS: test_c_header_symbols (alias and header name)\n");
}

// The diagnostics a type name that names nothing gets: a warning, unless a C header the
// document includes declares it.
static void test_unknown_type_warning(void)
{
    printf("Running test_unknown_type_warning...\n");
    write_c_header_fixtures();
    open_document(C_TEST_DIR "/unknown_types.zc",
                  "//> include: " C_TEST_DIR "/include\n"
                  "include <fake.h>\n"
                  "struct Known { x: int; }\n"
                  "struct Pak { a: Knwn; b: FakePoint; c: Known; }\n");
    char *diagnostics = NULL;
    for (int i = 0; i < 20 && !diagnostics; i++)
    {
        char *message = read_message();
        if (!message)
        {
            break;
        }
        if (strstr(message, "publishDiagnostics") && strstr(message, "unknown_types.zc"))
        {
            diagnostics = message;
        }
        else
        {
            free(message);
        }
    }
    if (!diagnostics)
    {
        fail("No diagnostics for unknown_types.zc");
    }
    if (!strstr(diagnostics, "Unknown type 'Knwn'") || !strstr(diagnostics, "Did you mean 'Known'"))
    {
        fail("A type name that names nothing must warn, with the closest name");
    }
    if (strstr(diagnostics, "'FakePoint'") || strstr(diagnostics, "Unknown type 'Known'"))
    {
        fail("A type of the program or of an included C header must not warn");
    }
    free(diagnostics);
    printf("PASS: test_unknown_type_warning\n");
}

static void test_c_header_reexports(void)
{
    printf("Running test_c_header_reexports...\n");
    write_c_header_fixtures();

    // A module that re-exports a header, found only through the module's own directive.
    write_file(C_TEST_DIR "/gfx_a.zc", "//> include: " C_TEST_DIR "/include_mod\n"
                                       "export import \"modonly.h\" as md;\n");
    const char *use_path = C_TEST_DIR "/use_a.zc";
    open_document(use_path, "import \"gfx_a.zc\"\n"
                            "\n"
                            "fn main() {\n"
                            "    md::mod_function();\n"
                            "}\n");

    // `zc build use_a.zc` applies the directive of gfx_a.zc too: nothing to warn about.
    int published = 0;
    int warned = 0;
    for (int i = 0; i < 20 && !published; i++)
    {
        char *message = read_message();
        if (!message)
        {
            break;
        }
        if (strstr(message, "publishDiagnostics") && strstr(message, "use_a.zc"))
        {
            published = 1;
            warned = strstr(message, "modonly.h") != NULL;
        }
        free(message);
    }
    if (!published || warned)
    {
        fail("A header found through an imported module's directive must not warn");
    }

    expect_definition(820, "re-exported name", use_path, 3, 10, "/include_mod/modonly.h", 0);
    expect_hover(821, "re-exported name", use_path, 3, 10, "Re-exported by `gfx_a.zc`");
    expect_definition(822, "re-exported alias", use_path, 3, 5, "/gfx_a.zc", 1);

    // An `extern fn` that declares a function of an included header.
    const char *extern_path = C_TEST_DIR "/gfx_b.zc";
    open_document(extern_path, "//> include: " C_TEST_DIR "/include\n"
                               "include <fake.h>\n"
                               "\n"
                               "extern fn fake_add(a: int, b: int) -> int;\n");
    expect_definition(823, "extern fn", extern_path, 3, 12, "/include/fake.h", 4);
    expect_hover(824, "extern fn", extern_path, 3, 12, "int fake_add(int a,");
    printf("PASS: test_c_header_reexports\n");
}

// Completion at (line, character) must offer `expected` with `kind`, and not the generic
// keyword list.
static void expect_completion(int id, const char *path, int line, int character,
                              const char *expected, int kind)
{
    cJSON *response = position_request(id, "textDocument/completion", path, line, character);
    cJSON *items = cJSON_GetObjectItem(response, "result");
    int found = 0;
    int keywords = 0;
    for (int i = 0; i < cJSON_GetArraySize(items); i++)
    {
        cJSON *label = cJSON_GetObjectItem(cJSON_GetArrayItem(items, i), "label");
        cJSON *item_kind = cJSON_GetObjectItem(cJSON_GetArrayItem(items, i), "kind");
        if (cJSON_IsString(label) && strcmp(label->valuestring, expected) == 0 &&
            cJSON_IsNumber(item_kind) && item_kind->valueint == kind)
        {
            found = 1;
        }
        if (cJSON_IsString(label) && strcmp(label->valuestring, "if") == 0)
        {
            keywords = 1;
        }
    }
    if (!found || keywords)
    {
        printf("Completion at %d:%d without %s (kind %d) or with keywords\n", line, character,
               expected, kind);
        fail("Wrong completion");
    }
    cJSON_Delete(response);
}

// Completion at (line, character) must not offer `unwanted`.
static void expect_no_completion(int id, const char *path, int line, int character,
                                 const char *unwanted)
{
    cJSON *response = position_request(id, "textDocument/completion", path, line, character);
    cJSON *items = cJSON_GetObjectItem(response, "result");
    for (int i = 0; i < cJSON_GetArraySize(items); i++)
    {
        cJSON *label = cJSON_GetObjectItem(cJSON_GetArrayItem(items, i), "label");
        if (cJSON_IsString(label) && strcmp(label->valuestring, unwanted) == 0)
        {
            printf("Completion at %d:%d offers %s\n", line, character, unwanted);
            fail("Wrong completion");
        }
    }
    cJSON_Delete(response);
}

// Completion and signature help show a function's signature as written, as the hover does: Zen C
// type names, not the C ones (int8_t, double), and the parameter names.
static void test_signature_as_written(void)
{
    printf("Running test_signature_as_written...\n");
    const char *path = "/tmp/test_signature_as_written.zc";
    const char *signature =
        "fn pick(x: i8, f: fn(int, int) -> int, label: string = \"a, b\") -> f64";
    open_document(path, "fn pick(x: i8, f: fn(int, int) -> int, label: string = \"a, b\") -> f64\n"
                        "{\n"
                        "    return 0.0;\n"
                        "}\n"
                        "fn main() {\n"
                        "    pick(1, \n"
                        "}\n");
    usleep(100000);

    cJSON *response = position_request(140, "textDocument/completion", path, 5, 8);
    cJSON *items = cJSON_GetObjectItem(response, "result");
    const char *detail = NULL;
    for (int i = 0; i < cJSON_GetArraySize(items); i++)
    {
        cJSON *item = cJSON_GetArrayItem(items, i);
        cJSON *label = cJSON_GetObjectItem(item, "label");
        if (cJSON_IsString(label) && strcmp(label->valuestring, "pick") == 0)
        {
            detail = cJSON_GetStringValue(cJSON_GetObjectItem(item, "detail"));
        }
    }
    if (!detail || strcmp(detail, signature) != 0)
    {
        printf("Completion detail of pick: %s\n", detail ? detail : "(none)");
        fail("Completion must show the function signature as written");
    }
    cJSON_Delete(response);

    // The commas inside a parameter's type or default value do not split it.
    const char *parameters[] = {"x: i8", "f: fn(int, int) -> int", "label: string = \"a, b\""};
    response = position_request(141, "textDocument/signatureHelp", path, 5, 12);
    cJSON *result = cJSON_GetObjectItem(response, "result");
    cJSON *sig = cJSON_GetArrayItem(cJSON_GetObjectItem(result, "signatures"), 0);
    const char *label = cJSON_GetStringValue(cJSON_GetObjectItem(sig, "label"));
    cJSON *params = cJSON_GetObjectItem(sig, "parameters");
    int ok = label && strcmp(label, signature) == 0 && cJSON_GetArraySize(params) == 3;
    for (int i = 0; ok && i < 3; i++)
    {
        const char *param =
            cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetArrayItem(params, i), "label"));
        ok = param && strcmp(param, parameters[i]) == 0;
    }
    if (!ok)
    {
        printf("Signature help: %s\n", cJSON_PrintUnformatted(result));
        fail("Signature help must show the function signature as written");
    }
    cJSON_Delete(response);
    printf("PASS: test_signature_as_written\n");
}

// The label of the signature help at (line, character) of `path`; NULL when it shows none.
static char *signature_label_at(int id, const char *path, int line, int character)
{
    cJSON *response = position_request(id, "textDocument/signatureHelp", path, line, character);
    cJSON *result = cJSON_GetObjectItem(response, "result");
    cJSON *sig = cJSON_GetArrayItem(cJSON_GetObjectItem(result, "signatures"), 0);
    const char *label = cJSON_GetStringValue(cJSON_GetObjectItem(sig, "label"));
    char *copy = label ? strdup(label) : NULL;
    cJSON_Delete(response);
    return copy;
}

static void expect_signature_label(int id, const char *path, int line, int character,
                                   const char *expected)
{
    char *label = signature_label_at(id, path, line, character);
    if (!label || strcmp(label, expected) != 0)
    {
        printf("Signature help at %d:%d: %s (expected %s)\n", line, character,
               label ? label : "(none)", expected);
        fail("Signature help must show the function that the call calls");
    }
    free(label);
}

// Signature help shows the function the call calls, as the hover finds it: a method called through
// its type or on a value, not another function of the same name.
static void test_signature_of_the_called_function(void)
{
    printf("Running test_signature_of_the_called_function...\n");
    const char *path = "/tmp/test_signature_of_the_called_function.zc";
    open_document(path, "fn create(size: int) -> int {\n"
                        "    return size;\n"
                        "}\n"
                        "struct Item {\n"
                        "    code: int;\n"
                        "}\n"
                        "impl Item {\n"
                        "    fn create(code: int, name: string) -> Item {\n"
                        "        return Item { code: code };\n"
                        "    }\n"
                        "    fn scaled(self, factor: int) -> int {\n"
                        "        return self.code * factor;\n"
                        "    }\n"
                        "}\n"
                        "fn main() {\n"
                        "    let item = Item::create(1, \"a\");\n"
                        "    let size = create(2);\n"
                        "    let big = item.scaled(3);\n"
                        "}\n");
    usleep(100000);

    expect_signature_label(142, path, 15, 28, "fn create(code: int, name: string) -> Item");
    expect_signature_label(143, path, 16, 22, "fn create(size: int) -> int");
    expect_signature_label(144, path, 17, 26, "fn scaled(self, factor: int) -> int");

    // While a call is written, the last parse has not read it and the index has no use there:
    // the type before `::` still decides which `create` it calls.
    const char *written = "/tmp/test_signature_of_a_call_being_written.zc";
    open_document(written, "fn create(size: int) -> int {\n"
                           "    return size;\n"
                           "}\n"
                           "struct Item {\n"
                           "    code: int;\n"
                           "}\n"
                           "impl Item {\n"
                           "    fn create(code: int, name: string) -> Item {\n"
                           "        return Item { code: code };\n"
                           "    }\n"
                           "}\n"
                           "fn main() {\n"
                           "    let item = Item::create(\n"
                           "}\n");
    usleep(100000);
    expect_signature_label(145, written, 12, 28, "fn create(code: int, name: string) -> Item");
    printf("PASS: test_signature_of_the_called_function\n");
}

static void test_c_header_completion(void)
{
    printf("Running test_c_header_completion...\n");
    write_c_header_fixtures();
    const char *path = C_TEST_DIR "/complete.zc";
    open_document(path, "//> include: " C_TEST_DIR "/include\n"
                        "import \"fake.h\" as fk;\n"
                        "\n"
                        "fn main() {\n"
                        "    fk::fake_\n"
                        "    fk::FAKE_O\n"
                        "    fk::\n"
                        "}\n");
    expect_completion(830, path, 4, 13, "fake_add", 3);
    expect_completion(831, path, 4, 13, "fake_nested", 3);
    expect_completion(832, path, 5, 14, "FAKE_ON", 20);
    expect_completion(833, path, 6, 8, "FakePoint", 22);
    // A header re-exported by an imported module (use_a.zc, from test_c_header_reexports).
    expect_completion(834, C_TEST_DIR "/use_a.zc", 3, 11, "mod_function", 3);
    printf("PASS: test_c_header_completion\n");
}

// The kind of the completion item `label` at (line, character) of `path`, or -1 if there is none.
static int completion_kind(int id, const char *path, int line, int character, const char *label)
{
    cJSON *response = position_request(id, "textDocument/completion", path, line, character);
    cJSON *items = cJSON_GetObjectItem(response, "result");
    int kind = -1;
    for (int i = 0; i < cJSON_GetArraySize(items) && kind < 0; i++)
    {
        cJSON *item = cJSON_GetArrayItem(items, i);
        cJSON *item_label = cJSON_GetObjectItem(item, "label");
        if (cJSON_IsString(item_label) && strcmp(item_label->valuestring, label) == 0)
        {
            kind = cJSON_GetObjectItem(item, "kind")->valueint;
        }
    }
    cJSON_Delete(response);
    return kind;
}

// Whether the completion item `label` at (line, character) of `path` runs a command once accepted.
static int completion_has_command(int id, const char *path, int line, int character,
                                  const char *label)
{
    cJSON *response = position_request(id, "textDocument/completion", path, line, character);
    cJSON *items = cJSON_GetObjectItem(response, "result");
    int has_command = 0;
    for (int i = 0; i < cJSON_GetArraySize(items); i++)
    {
        cJSON *item = cJSON_GetArrayItem(items, i);
        cJSON *item_label = cJSON_GetObjectItem(item, "label");
        if (cJSON_IsString(item_label) && strcmp(item_label->valuestring, label) == 0)
        {
            has_command = cJSON_GetObjectItem(item, "command") != NULL;
        }
    }
    cJSON_Delete(response);
    return has_command;
}

static void test_qualified_member_completion(void)
{
    printf("Running test_qualified_member_completion...\n");
    // The members after `.` are those of the type the value has, `const` and pointers aside.
    // Line 0: struct Inner { depth: int; }
    // Line 1: struct Pak { size: int; inner: Inner; }
    // Line 2: impl Pak { fn total(self) -> int { return self.size; } }
    // Line 3: fn use_pak(p: Pak) {
    // Line 4:     let a: const Pak = p;
    // Line 5:     let b: const Pak* = &a;
    // Line 6:     a.size;
    // Line 7:     b.size;
    // Line 8:     a.inner.depth;
    // Line 9: }
    const char *path = "/tmp/test_qualified_member_completion.zc";
    send_request(
        "{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
        "{\"textDocument\": {\"uri\": \"file:///tmp/test_qualified_member_completion.zc\", "
        "\"languageId\": \"zenc\", \"version\": 1, \"text\": \"struct Inner { depth: int; "
        "}\\nstruct Pak { size: int; inner: Inner; }\\nimpl Pak { fn total(self) -> int { "
        "return self.size; } }\\nfn use_pak(p: Pak) {\\n    let a: const Pak = p;\\n    "
        "let b: const Pak* = &a;\\n    a.size;\\n    b.size;\\n    a.inner.depth;\\n}\\n\"}}}");
    usleep(100000);
    expect_completion(978, path, 6, 6, "size", 5);  // Field
    expect_completion(979, path, 6, 6, "total", 2); // Method
    expect_completion(980, path, 7, 6, "size", 5);
    expect_completion(981, path, 8, 12, "depth", 5);
    printf("PASS: test_qualified_member_completion\n");
}

static void test_type_position_completion(void)
{
    printf("Running test_type_position_completion...\n");
    // Where a type goes, completion offers the types (primitives, structs, aliases) and not the
    // functions; at the top level too, where it offered no primitive. The value of a field in a
    // struct literal is no type.
    const char *path = "/tmp/test_type_position_completion.zc";
    open_document(path, "struct Unit { size: u16; }\n"                                 // Line 0
                        "alias Word = u16;\n"                                          // Line 1
                        "fn use_unit(unit: Unit, word: Word) -> usize { return 0; }\n" // Line 2
                        "fn main() {\n"                                                // Line 3
                        "    let w: Word = 1;\n"                                       // Line 4
                        "    let p = Unit { size: use_unit(Unit { size: 1 }, w) };\n"  // Line 5
                        "}\n");
    usleep(100000);
    // Cursor after the first letter of the type, as while typing it.
    if (completion_kind(1401, path, 0, 21, "u16") != LSP_COMPLETION_KEYWORD ||
        completion_kind(1402, path, 0, 21, "use_unit") != -1)
    {
        fail("The type of a struct field completes with the types");
    }
    if (completion_kind(1403, path, 1, 14, "u16") != LSP_COMPLETION_KEYWORD ||
        completion_kind(1404, path, 1, 14, "use_unit") != -1)
    {
        fail("The right side of an alias completes with the types");
    }
    if (completion_kind(1405, path, 2, 31, "Word") != LSP_COMPLETION_STRUCT)
    {
        fail("The type of a parameter completes with the aliases");
    }
    if (completion_kind(1406, path, 2, 40, "usize") != LSP_COMPLETION_KEYWORD ||
        completion_kind(1407, path, 2, 40, "use_unit") != -1)
    {
        fail("The return type completes with the types");
    }
    if (completion_kind(1408, path, 4, 12, "Word") != LSP_COMPLETION_STRUCT)
    {
        fail("The type of a let completes with the aliases");
    }
    if (completion_kind(1409, path, 5, 26, "use_unit") != LSP_COMPLETION_FUNCTION)
    {
        fail("The value of a field in a struct literal completes with the functions");
    }
    printf("PASS: test_type_position_completion\n");
}

static void test_literal_field_completion(void)
{
    printf("Running test_literal_field_completion...\n");
    // Where a field's name goes in a struct literal, completion offers the fields the literal does
    // not give yet. A block after a name that is no struct (`if done {`) completes as before.
    // The literal is still being written, so the document does not parse.
    const char *literal = "/tmp/test_literal_field_completion.zc";
    open_document(literal, "struct Inner { depth: int; width: int; }\n"        // Line 0
                           "struct Outer { inner: Inner; size: int; }\n"       // Line 1
                           "fn make() -> Outer {\n"                            // Line 2
                           "    return Outer { inner: Inner { depth: 1 }, s\n" // Line 3
                           "}\n");
    // A document that parses: the parameters of the function are offered from its AST.
    const char *block = "/tmp/test_literal_field_completion_block.zc";
    open_document(block, "struct Inner { depth: int; width: int; }\n" // Line 0
                         "fn check(done: bool) {\n"                   // Line 1
                         "    if done {\n"                            // Line 2
                         "        d\n"                                // Line 3
                         "    }\n"                                    // Line 4
                         "}\n");
    usleep(100000);
    if (completion_kind(1410, literal, 3, 47, "size") != LSP_COMPLETION_FIELD ||
        completion_kind(1411, literal, 3, 47, "inner") != -1)
    {
        fail("A struct literal completes with the fields it does not give yet");
    }
    if (completion_kind(1412, block, 3, 9, "done") != LSP_COMPLETION_VARIABLE ||
        completion_kind(1413, block, 3, 9, "depth") != -1)
    {
        fail("A block after a name that is no struct completes as before");
    }
    printf("PASS: test_literal_field_completion\n");
}

// The labels of the completion at (line, character) that `trigger` opened, as an editor asks
// when that character is typed, joined by spaces; NULL `trigger` asks for it as Ctrl+Space does.
static void completion_labels(int id, const char *path, int line, int character,
                              const char *trigger, char *out, size_t out_size)
{
    char context[128] = "";
    if (trigger)
    {
        snprintf(context, sizeof(context),
                 ", \"context\": {\"triggerKind\": 2, \"triggerCharacter\": \"%s\"}", trigger);
    }
    char json[1024];
    snprintf(json, sizeof(json),
             "{\"jsonrpc\": \"2.0\", \"id\": %d, \"method\": \"textDocument/completion\", "
             "\"params\": {\"textDocument\": {\"uri\": \"file://%s\"}, \"position\": {\"line\": "
             "%d, \"character\": %d}%s}}",
             id, path, line, character, context);
    send_request(json);
    char *response = wait_for_response(id);
    cJSON *parsed = response ? cJSON_Parse(response) : NULL;
    free(response);
    if (!parsed)
    {
        fail("No response for a completion request");
    }
    cJSON *items = cJSON_GetObjectItem(parsed, "result");
    out[0] = '\0';
    for (int i = 0; i < cJSON_GetArraySize(items); i++)
    {
        cJSON *label = cJSON_GetObjectItem(cJSON_GetArrayItem(items, i), "label");
        if (cJSON_IsString(label) && strlen(out) + strlen(label->valuestring) + 2 < out_size)
        {
            strcat(out, label->valuestring);
            strcat(out, " ");
        }
    }
    cJSON_Delete(parsed);
}

static void test_scope_completion_trigger(void)
{
    printf("Running test_scope_completion_trigger...\n");
    // Typing the second `:` of `Color::` opens the variants; a single `:` (a `let`'s type, a
    // field of a struct literal, the first of `::`) opens nothing, though asking for the
    // completion there still offers what fits.
    const char *path = "/tmp/test_scope_completion_trigger.zc";
    open_document(path, "enum Color { Red, Green }\n" // Line 0
                        "struct Point { x: int; }\n"  // Line 1
                        "fn main() {\n"               // Line 2
                        "    let c = Color::\n"       // Line 3
                        "    let p = Point { x:\n"    // Line 4
                        "    let w:\n"                // Line 5
                        "}\n");
    usleep(100000);
    char labels[4096];
    completion_labels(1701, path, 3, 19, ":", labels, sizeof(labels));
    if (!strstr(labels, "Red ") || !strstr(labels, "Green "))
    {
        printf("Completion after `Color::`: %s\n", labels);
        fail("The second `:` of `Color::` opens the variants of the enum");
    }
    completion_labels(1702, path, 3, 18, ":", labels, sizeof(labels));
    if (labels[0])
    {
        printf("Completion after `Color:`: %s\n", labels);
        fail("The first `:` of `::` opens nothing");
    }
    completion_labels(1703, path, 4, 22, ":", labels, sizeof(labels));
    if (labels[0])
    {
        printf("Completion after `Point { x:`: %s\n", labels);
        fail("The `:` of a field in a struct literal opens nothing");
    }
    completion_labels(1704, path, 5, 10, ":", labels, sizeof(labels));
    if (labels[0])
    {
        printf("Completion after `let w:`: %s\n", labels);
        fail("The `:` of a let's type opens nothing");
    }
    completion_labels(1705, path, 5, 10, NULL, labels, sizeof(labels));
    if (!strstr(labels, "int "))
    {
        printf("Completion asked for after `let w:`: %s\n", labels);
        fail("Asking for the completion after a `:` still offers what fits");
    }
    printf("PASS: test_scope_completion_trigger\n");
}

static void test_module_alias_completion(void)
{
    printf("Running test_module_alias_completion...\n");
    // After the alias of an imported module, what the module declares; after `alias::Type::`, the
    // variants and functions of that module's type, not those of a type of the same name in
    // another module.
    mkdir(C_TEST_DIR, 0755);
    const char *math = C_TEST_DIR "/alias_math.zc";
    const char *math_text = "enum Axis { Horizontal, Vertical }\n"
                            "struct Vector { x: int; }\n"
                            "impl Vector {\n"
                            "    fn new(x: int) -> Vector { return Vector { x: x }; }\n"
                            "}\n"
                            "fn add(a: int, b: int) -> int { return a + b; }\n"
                            "fn absolute(a: int) -> int { return a; }\n";
    const char *physics = C_TEST_DIR "/alias_physics.zc";
    const char *physics_text = "struct Vector { x: f64; }\n"
                               "impl Vector {\n"
                               "    fn create(x: f64) -> Vector { return Vector { x: x }; }\n"
                               "}\n";
    write_file(math, math_text);
    write_file(physics, physics_text);
    open_document(math, math_text);
    open_document(physics, physics_text);
    const char *path = C_TEST_DIR "/alias_use.zc";
    open_document(path, "import \"alias_math.zc\" as math\n"   // Line 0
                        "import \"alias_physics.zc\" as phy\n" // Line 1
                        "fn main() {\n"                        // Line 2
                        "    let a = math::\n"                 // Line 3
                        "    let b = math::ab\n"               // Line 4
                        "    let c = math::Vector::\n"         // Line 5
                        "    let d = phy::Vector::\n"          // Line 6
                        "    let e = math::Axis::\n"           // Line 7
                        "}\n");
    usleep(100000);
    char labels[4096];
    completion_labels(1711, path, 3, 18, ":", labels, sizeof(labels));
    if (!strstr(labels, "Axis ") || !strstr(labels, "Vector ") || !strstr(labels, "add ") ||
        !strstr(labels, "absolute "))
    {
        printf("Completion after `math::`: %s\n", labels);
        fail("After the alias of a module, what the module declares");
    }
    completion_labels(1712, path, 4, 20, NULL, labels, sizeof(labels));
    if (!strstr(labels, "absolute "))
    {
        printf("Completion after `math::ab`: %s\n", labels);
        fail("A name being typed after the alias of a module");
    }
    completion_labels(1713, path, 5, 26, ":", labels, sizeof(labels));
    if (!strstr(labels, "new ") || strstr(labels, "create "))
    {
        printf("Completion after `math::Vector::`: %s\n", labels);
        fail("After `alias::Type::`, the functions of that module's type only");
    }
    completion_labels(1714, path, 6, 25, ":", labels, sizeof(labels));
    if (!strstr(labels, "create ") || strstr(labels, "new "))
    {
        printf("Completion after `phy::Vector::`: %s\n", labels);
        fail("After `alias::Type::`, the functions of the other module's type only");
    }
    completion_labels(1715, path, 7, 24, ":", labels, sizeof(labels));
    if (!strstr(labels, "Horizontal ") || !strstr(labels, "Vertical "))
    {
        printf("Completion after `math::Axis::`: %s\n", labels);
        fail("After `alias::Enum::`, the variants of the module's enum");
    }
    printf("PASS: test_module_alias_completion\n");
}

static void test_import_path_completion(void)
{
    printf("Running test_import_path_completion...\n");
    // In the string of an import, the directories and modules its path can name: next to the
    // file, in a directory of it, and in the standard library. Not the file itself, nothing else
    // of where the server runs or the compiler is, and nothing of this after a `/` that divides.
    // `./` and `../` are the file's directory and its parent.
    mkdir(C_TEST_DIR, 0755);
    mkdir(C_TEST_DIR "/imp_sub", 0755);
    write_file(C_TEST_DIR "/imp_a.zc", "fn a() {}\n");
    write_file(C_TEST_DIR "/imp_sub/b.zc", "fn b() {}\n");
    const char *path = C_TEST_DIR "/imp_use.zc";
    open_document(path, "import \"imp_\n"            // Line 0
                        "import \"imp_sub/\n"        // Line 1
                        "import \"std/ve\n"          // Line 2
                        "import { a } from \"imp_\n" // Line 3
                        "let x = 1 / 2;\n"           // Line 4
                        "import \"./imp_\n"          // Line 5
                        "import \"../zc_lsp_c/imp_\n" // Line 6
                        "import \"sr\n");            // Line 7
    usleep(100000);
    char labels[8192];
    completion_labels(1720, path, 0, 12, NULL, labels, sizeof(labels));
    if (!strstr(labels, "imp_a.zc ") || !strstr(labels, "imp_sub/ ") || strstr(labels, "imp_use"))
    {
        printf("Completion in `import \"imp_`: %s\n", labels);
        fail("In an import, the modules and directories next to the file, not the file itself");
    }
    if (!completion_has_command(1728, path, 0, 12, "imp_sub/") ||
        completion_has_command(1729, path, 0, 12, "imp_a.zc"))
    {
        fail("Accepting a directory in an import asks for completion again; a module does not");
    }
    completion_labels(1721, path, 1, 16, "/", labels, sizeof(labels));
    if (strcmp(labels, "b.zc ") != 0)
    {
        printf("Completion in `import \"imp_sub/`: %s\n", labels);
        fail("In an import, the modules of the directory the path names");
    }
    completion_labels(1722, path, 2, 14, NULL, labels, sizeof(labels));
    if (!strstr(labels, "vec.zc "))
    {
        printf("Completion in `import \"std/ve`: %s\n", labels);
        fail("In an import, the modules of the standard library");
    }
    completion_labels(1723, path, 3, 22, NULL, labels, sizeof(labels));
    if (!strstr(labels, "imp_a.zc "))
    {
        printf("Completion in `import { a } from \"imp_`: %s\n", labels);
        fail("In an import one by one, the modules next to the file");
    }
    completion_labels(1724, path, 4, 11, "/", labels, sizeof(labels));
    if (labels[0])
    {
        printf("Completion after a division: %s\n", labels);
        fail("A `/` outside an import offers nothing");
    }
    completion_labels(1725, path, 5, 14, NULL, labels, sizeof(labels));
    if (!strstr(labels, "imp_a.zc ") || strstr(labels, "std/"))
    {
        printf("Completion in `import \"./imp_`: %s\n", labels);
        fail("`./` is the directory of the file only");
    }
    completion_labels(1726, path, 6, 24, NULL, labels, sizeof(labels));
    if (!strstr(labels, "imp_a.zc "))
    {
        printf("Completion in `import \"../zc_lsp_c/imp_`: %s\n", labels);
        fail("`../` is the parent of the file's directory");
    }
    // The server runs in the compiler's repository, whose src/ no program imports.
    completion_labels(1727, path, 7, 10, NULL, labels, sizeof(labels));
    if (strstr(labels, "src/"))
    {
        printf("Completion in `import \"sr`: %s\n", labels);
        fail("Only the standard library comes from where the server runs or the compiler is");
    }
    printf("PASS: test_import_path_completion\n");
}

static void test_trait_value_completion(void)
{
    printf("Running test_trait_value_completion...\n");
    // A value of a trait offers the trait's methods after `.`, with `self` and without it. Its
    // type is a struct named like the trait, which is no struct of a C header.
    const char *path = "/tmp/test_trait_value_completion.zc";
    open_document(path, "trait Shape {\n"                            // Line 0
                        "    fn area(self) -> int;\n"                // Line 1
                        "    fn sides() -> int;\n"                   // Line 2
                        "}\n"                                        // Line 3
                        "fn measure(shape: Shape) -> int {\n"        // Line 4
                        "    return shape.area() + shape.sides();\n" // Line 5
                        "}\n");
    usleep(100000);
    // Right after the `.` of `shape.area()` and of `shape.sides()`.
    if (completion_kind(1414, path, 5, 17, "area") != LSP_COMPLETION_METHOD ||
        completion_kind(1415, path, 5, 32, "sides") != LSP_COMPLETION_METHOD)
    {
        fail("A value of a trait completes with the trait's methods");
    }
    printf("PASS: test_trait_value_completion\n");
}

// The text that the completion item `label` at (line, character) inserts, in `out`; empty when
// it is not offered.
static void completion_insert_text(int id, const char *path, int line, int character,
                                   const char *label, char *out, size_t size)
{
    cJSON *response = position_request(id, "textDocument/completion", path, line, character);
    cJSON *items = cJSON_GetObjectItem(response, "result");
    out[0] = 0;
    for (int i = 0; i < cJSON_GetArraySize(items); i++)
    {
        cJSON *item = cJSON_GetArrayItem(items, i);
        cJSON *item_label = cJSON_GetObjectItem(item, "label");
        cJSON *insert = cJSON_GetObjectItem(item, "insertText");
        if (cJSON_IsString(item_label) && strcmp(item_label->valuestring, label) == 0 &&
            cJSON_IsString(insert))
        {
            snprintf(out, size, "%s", insert->valuestring);
        }
    }
    cJSON_Delete(response);
}

static void test_trait_impl_completion(void)
{
    printf("Running test_trait_impl_completion...\n");
    // Where a method of an impl of a trait goes, completion offers the trait's methods that the
    // impl does not define yet, with the signature written in the trait and an empty body.
    const char *path = "/tmp/test_trait_impl_completion.zc";
    const char *head = "trait Shape {\n"                                   // Line 0
                       "    fn area(self) -> int;\n"                       // Line 1
                       "    fn sides() -> int;\n"                          // Line 2
                       "}\n"                                               // Line 3
                       "struct Square { side: int; }\n"                    // Line 4
                       "impl Shape for Square {\n"                         // Line 5
                       "    fn area(self) -> int { return self.side; }\n"; // Line 6
    char text[1024];
    snprintf(text, sizeof(text),
             "%s"
             "    \n"                                               // Line 7
             "}\n"                                                  // Line 8
             "impl Square {\n"                                      // Line 9
             "    fn half(self) -> int { return self.side / 2; }\n" // Line 10
             "    \n"                                               // Line 11
             "}\n",
             head);
    open_document(path, text);
    usleep(100000);
    char insert[256];
    completion_insert_text(1416, path, 7, 4, "sides", insert, sizeof(insert));
    if (strcmp(insert, "fn sides() -> int {\n    $0\n}") != 0)
    {
        printf("Inserted: '%s'\n", insert);
        fail("An impl of a trait completes with the trait's methods it lacks");
    }
    // `area` is defined already; an impl of the type alone implements no trait.
    expect_no_completion(1417, path, 7, 4, "area");
    expect_no_completion(1418, path, 7, 4, "if");
    expect_no_completion(1419, path, 11, 4, "sides");

    // After the `fn` of a method being written, which leaves the file without parsing, the
    // signature goes without its `fn`.
    snprintf(text, sizeof(text), "%s    fn si\n}\n", head);
    open_document(path, text);
    usleep(100000);
    completion_insert_text(1420, path, 7, 9, "sides", insert, sizeof(insert));
    if (strcmp(insert, "sides() -> int {\n    $0\n}") != 0)
    {
        printf("Inserted: '%s'\n", insert);
        fail("After `fn`, a method of the trait completes without `fn`");
    }
    printf("PASS: test_trait_impl_completion\n");
}

static void test_type_from_imported_file(void)
{
    printf("Running test_type_from_imported_file...\n");
    // The server parses the whole workspace with one context, so two files that declare a type of
    // the same name (a struct and a trait) are both registered: a file that names it goes to the
    // one it imports, in go to definition and in the members after `.`.
    mkdir(C_TEST_DIR, 0755);
    open_document(C_TEST_DIR "/visible_record.zc", "struct Header { key: int; value: int; }\n");
    open_document(C_TEST_DIR "/visible_trait.zc", "trait Header { fn size(self) -> int; }\n");
    const char *uses_trait = C_TEST_DIR "/visible_uses_trait.zc";
    open_document(uses_trait, "import \"./visible_trait.zc\";\n" // Line 0
                              "fn measure(h: Header) -> int {\n" // Line 1
                              "    return h.size();\n"           // Line 2
                              "}\n");
    const char *uses_record = C_TEST_DIR "/visible_uses_record.zc";
    open_document(uses_record, "import \"./visible_record.zc\";\n" // Line 0
                               "fn read(h: Header) -> int {\n"     // Line 1
                               "    return h.key;\n"               // Line 2
                               "}\n");
    usleep(100000);
    expect_definition(1501, "Header of the imported trait", uses_trait, 1, 14, "/visible_trait.zc",
                      0);
    expect_definition(1502, "Header of the imported struct", uses_record, 1, 11,
                      "/visible_record.zc", 0);
    // Right after the `.` of `h.size()` and of `h.key`.
    if (completion_kind(1503, uses_trait, 2, 13, "key") != -1 ||
        completion_kind(1504, uses_record, 2, 13, "key") != LSP_COMPLETION_FIELD)
    {
        fail("The members after `.` are those of the type the file imports");
    }
    printf("PASS: test_type_from_imported_file\n");
}

static void test_importers_follow_an_edit(void)
{
    printf("Running test_importers_follow_an_edit...\n");
    // An open document resolves what it uses with the files it imports, directly or through
    // another import, as they are now: an edit to one of them, or closing it without saving,
    // changes what the document finds, though the document itself is not edited.
    mkdir(C_TEST_DIR, 0755);
    const char *declares = C_TEST_DIR "/stale_console.zc";
    const char *on_disk = "struct Console { n: int; }\n"
                          "impl Console {\n"
                          "    fn create() -> Console { return Console { n: 0 }; }\n"
                          "}\n";
    open_document(declares, on_disk);
    const char *imports = C_TEST_DIR "/stale_run.zc";
    open_document(imports, "import \"./stale_console.zc\";\n"    // Line 0
                           "fn stale_run(c: Console*) -> bool {\n" // Line 1
                           "    return c.finished();\n"           // Line 2
                           "}\n");
    const char *imports_through = C_TEST_DIR "/stale_main.zc";
    open_document(imports_through, "import \"./stale_run.zc\";\n"          // Line 0
                                   "fn stale_speed(c: Console*) -> int {\n" // Line 1
                                   "    return c.speed;\n"                 // Line 2
                                   "}\n");
    usleep(100000);
    expect_definition(1601, "finished before it is declared", imports, 2, 14, NULL, 0);
    expect_definition(1602, "speed before it is declared", imports_through, 2, 14, NULL, 0);

    change_document(declares, 2,
                    "struct Console { n: int; speed: int; }\n"                // Line 0
                    "impl Console {\n"                                        // Line 1
                    "    fn finished(self) -> bool { return false; }\n"       // Line 2
                    "    fn create() -> Console { return Console { n: 0, speed: 0 }; }\n"
                    "}\n");
    usleep(100000);
    expect_definition(1603, "finished once declared", imports, 2, 14, "/stale_console.zc", 2);
    expect_definition(1604, "speed once declared", imports_through, 2, 14, "/stale_console.zc",
                      0);

    // Closed without saving: the file on disk has no field `speed`.
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didClose\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file://" C_TEST_DIR "/stale_console.zc\"}}}");
    usleep(100000);
    expect_definition(1605, "speed after closing unsaved", imports_through, 2, 14, NULL, 0);

    // Changed on disk while closed (another program, a branch checked out): the client reports
    // it, and the documents that import the file see the new text.
    write_file(declares, "struct Console { n: int; speed: int; }\n"
                         "impl Console {\n"
                         "    fn create() -> Console { return Console { n: 0, speed: 0 }; }\n"
                         "}\n");
    // An open document stays the client's text, whatever its file on disk says.
    write_file(imports, "fn disk_run() {}\n");
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"workspace/didChangeWatchedFiles\", "
                 "\"params\": {\"changes\": [{\"uri\": \"file://" C_TEST_DIR
                 "/stale_console.zc\", \"type\": 2}, {\"uri\": \"file://" C_TEST_DIR
                 "/stale_run.zc\", \"type\": 2}]}}");
    usleep(100000);
    expect_definition(1606, "speed once changed on disk", imports_through, 2, 14,
                      "/stale_console.zc", 0);
    char *symbol = first_symbol(1607, imports);
    if (strcmp(symbol, "stale_run") != 0)
    {
        printf("Open document changed on disk: first symbol %s\n", symbol);
        fail("An open document must stay the client's text when its file changes on disk");
    }
    free(symbol);
    printf("PASS: test_importers_follow_an_edit\n");
}

// The first edit of the first code action at (line, character), as "line:col-line:col newText";
// empty when there is no action.
static void code_action_edit(int id, const char *path, int line, int character, char *out,
                             size_t size)
{
    char json[1024];
    snprintf(json, sizeof(json),
             "{\"jsonrpc\": \"2.0\", \"id\": %d, \"method\": \"textDocument/codeAction\", "
             "\"params\": {\"textDocument\": {\"uri\": \"file://%s\"}, \"range\": {\"start\": "
             "{\"line\": %d, \"character\": %d}, \"end\": {\"line\": %d, \"character\": %d}}, "
             "\"context\": {\"diagnostics\": []}}}",
             id, path, line, character, line, character);
    send_request(json);
    char *response = wait_for_response(id);
    cJSON *parsed = response ? cJSON_Parse(response) : NULL;
    free(response);
    if (!parsed)
    {
        fail("No response for a code action request");
    }
    out[0] = 0;
    cJSON *action = cJSON_GetArrayItem(cJSON_GetObjectItem(parsed, "result"), 0);
    cJSON *changes = cJSON_GetObjectItem(cJSON_GetObjectItem(action, "edit"), "changes");
    cJSON *edit = changes && changes->child ? cJSON_GetArrayItem(changes->child, 0) : NULL;
    if (edit)
    {
        cJSON *range = cJSON_GetObjectItem(edit, "range");
        cJSON *start = cJSON_GetObjectItem(range, "start");
        cJSON *end = cJSON_GetObjectItem(range, "end");
        snprintf(out, size, "%d:%d-%d:%d %s", cJSON_GetObjectItem(start, "line")->valueint,
                 cJSON_GetObjectItem(start, "character")->valueint,
                 cJSON_GetObjectItem(end, "line")->valueint,
                 cJSON_GetObjectItem(end, "character")->valueint,
                 cJSON_GetObjectItem(edit, "newText")->valuestring);
    }
    cJSON_Delete(parsed);
}

static void expect_code_action_edit(int id, const char *path, int line, int character,
                                    const char *expected)
{
    char edit[1024];
    code_action_edit(id, path, line, character, edit, sizeof(edit));
    if (strcmp(edit, expected) != 0)
    {
        printf("Code action at %d:%d: '%s', expected '%s'\n", line, character, edit, expected);
        fail("Wrong code action");
    }
}

static void test_implement_trait_action(void)
{
    printf("Running test_implement_trait_action...\n");
    // In the header or the body of an impl of a trait, a code action writes the trait's methods
    // that the impl lacks, after its last member and one level deeper than the impl.
    const char *path = "/tmp/test_implement_trait_action.zc";
    open_document(path, "trait Shape {\n"                                  // Line 0
                        "    fn area(self) -> int;\n"                      // Line 1
                        "    fn sides() -> int;\n"                         // Line 2
                        "}\n"                                              // Line 3
                        "trait Named { fn name(self) -> string; }\n"       // Line 4
                        "struct Square { side: int; }\n"                   // Line 5
                        "impl Shape for Square {\n"                        // Line 6
                        "    fn area(self) -> int { return self.side; }\n" // Line 7
                        "}\n"                                              // Line 8
                        "impl Named for Square {}\n"                       // Line 9
                        "impl Square {}\n");                               // Line 10
    usleep(100000);
    // On the trait's name in the header; between `{}`.
    expect_code_action_edit(1421, path, 6, 8, "7:46-8:0 \n\n    fn sides() -> int {\n    }\n");
    expect_code_action_edit(1422, path, 9, 23,
                            "9:23-9:23 \n    fn name(self) -> string {\n    }\n");
    // An impl of the type alone, and a struct.
    expect_code_action_edit(1423, path, 10, 13, "");
    expect_code_action_edit(1424, path, 5, 3, "");
    printf("PASS: test_implement_trait_action\n");
}

// The code actions at (line, character), each as "title|newText" and separated by ";".
static void code_action_imports(int id, const char *path, int line, int character, char *out,
                                size_t size)
{
    char json[1024];
    snprintf(json, sizeof(json),
             "{\"jsonrpc\": \"2.0\", \"id\": %d, \"method\": \"textDocument/codeAction\", "
             "\"params\": {\"textDocument\": {\"uri\": \"file://%s\"}, \"range\": {\"start\": "
             "{\"line\": %d, \"character\": %d}, \"end\": {\"line\": %d, \"character\": %d}}, "
             "\"context\": {\"diagnostics\": []}}}",
             id, path, line, character, line, character);
    send_request(json);
    char *response = wait_for_response(id);
    cJSON *parsed = response ? cJSON_Parse(response) : NULL;
    free(response);
    if (!parsed)
    {
        fail("No response for a code action request");
    }
    size_t used = 0;
    out[0] = 0;
    cJSON *action = NULL;
    cJSON_ArrayForEach(action, cJSON_GetObjectItem(parsed, "result"))
    {
        cJSON *changes = cJSON_GetObjectItem(cJSON_GetObjectItem(action, "edit"), "changes");
        cJSON *edit = changes && changes->child ? cJSON_GetArrayItem(changes->child, 0) : NULL;
        int written = snprintf(out + used, size - used, "%s%s|%s", used ? ";" : "",
                               cJSON_GetObjectItem(action, "title")->valuestring,
                               edit ? cJSON_GetObjectItem(edit, "newText")->valuestring : "");
        used += written > 0 && (size_t)written < size - used ? (size_t)written : 0;
    }
    cJSON_Delete(parsed);
}

static void expect_import_actions(int id, const char *path, int line, int character,
                                  const char *expected)
{
    char actions[2048];
    code_action_imports(id, path, line, character, actions, sizeof(actions));
    if (strcmp(actions, expected) != 0)
    {
        printf("Code actions at %d:%d: '%s', expected '%s'\n", line, character, actions, expected);
        fail("Wrong import actions");
    }
}

// The next diagnostics the server publishes for a document whose path ends in `name`; the caller
// frees them.
static char *next_diagnostics(const char *name)
{
    for (int i = 0; i < 50; i++)
    {
        char *message = read_message();
        if (!message)
        {
            break;
        }
        if (strstr(message, "publishDiagnostics") && strstr(message, name))
        {
            return message;
        }
        free(message);
    }
    printf("No diagnostics for %s\n", name);
    fail("Missing diagnostics");
}

// The completion items `label` at (line, character), each as "description|import it adds" and
// separated by ";"; an item without an import is "|".
static void completion_imports(int id, const char *path, int line, int character, const char *label,
                               char *out, size_t size)
{
    cJSON *response = position_request(id, "textDocument/completion", path, line, character);
    size_t used = 0;
    out[0] = 0;
    cJSON *item = NULL;
    cJSON_ArrayForEach(item, cJSON_GetObjectItem(response, "result"))
    {
        const char *item_label = cJSON_GetStringValue(cJSON_GetObjectItem(item, "label"));
        if (!item_label || strcmp(item_label, label) != 0)
        {
            continue;
        }
        const char *description = cJSON_GetStringValue(
            cJSON_GetObjectItem(cJSON_GetObjectItem(item, "labelDetails"), "description"));
        cJSON *edit = cJSON_GetArrayItem(cJSON_GetObjectItem(item, "additionalTextEdits"), 0);
        const char *text = edit ? cJSON_GetStringValue(cJSON_GetObjectItem(edit, "newText")) : NULL;
        int written = snprintf(out + used, size - used, "%s%s|%s", used ? ";" : "",
                               description ? description : "", text ? text : "");
        used += written > 0 && (size_t)written < size - used ? (size_t)written : 0;
    }
    cJSON_Delete(response);
}

static void test_import_type_action(void)
{
    printf("Running test_import_type_action...\n");
    // On a type that the file does not see, a code action imports each file that declares it: the
    // nearest first, written as the parser resolves an import, after the file's last import.
    mkdir("/tmp/zc_import_type", 0755);
    mkdir("/tmp/zc_import_type/a", 0755);
    mkdir("/tmp/zc_import_type/b", 0755);
    open_document("/tmp/zc_import_type/a/shapes.zc", "struct Polygon { sides: int; }\n");
    open_document("/tmp/zc_import_type/b/shapes.zc", "struct Polygon { name: int; }\n");
    open_document("/tmp/zc_import_type/a/util.zc", "fn twice(x: int) -> int { return x * 2; }\n");
    const char *main_path = "/tmp/zc_import_type/main.zc";
    open_document(main_path, "import \"a/util.zc\";\n"    // Line 0
                             "fn area(s: Polygon) {}\n"); // Line 1
    const char *nested_path = "/tmp/zc_import_type/a/nested.zc";
    open_document(nested_path, "fn sides(s: Polygon) {}\n");
    const char *seen_path = "/tmp/zc_import_type/seen.zc";
    open_document(seen_path, "import \"a/shapes.zc\"\n"
                             "fn seen(s: Polygon) {}\n");
    usleep(200000);
    // After the last import, with its `;`; from a folder, the one beside it first, then `../`.
    expect_import_actions(1425, main_path, 1, 12,
                          "Import Polygon from \"a/shapes.zc\"|\nimport \"a/shapes.zc\";;"
                          "Import Polygon from \"b/shapes.zc\"|\nimport \"b/shapes.zc\";");
    expect_import_actions(1426, nested_path, 0, 13,
                          "Import Polygon from \"shapes.zc\"|import \"shapes.zc\"\n\n;"
                          "Import Polygon from \"../b/shapes.zc\"|import \"../b/shapes.zc\"\n\n");
    // A type the file sees, and a name that is no type.
    expect_import_actions(1427, seen_path, 1, 12, "");
    expect_import_actions(1428, main_path, 1, 4, "");

    // Completion offers the type once for each file that declares it, with its import.
    char items[1024];
    const char *typing_path = "/tmp/zc_import_type/typing.zc";
    open_document(typing_path, "import \"a/util.zc\"\n" // Line 0
                               "fn c(p: Pol) {}\n");    // Line 1
    usleep(100000);
    completion_imports(1429, typing_path, 1, 11, "Polygon", items, sizeof(items));
    if (strcmp(items,
               "a/shapes.zc|\nimport \"a/shapes.zc\";b/shapes.zc|\nimport \"b/shapes.zc\"") != 0)
    {
        printf("Completion of Polygon: '%s'\n", items);
        fail("A type the file does not see completes with the import of each file");
    }
    // Where the file sees it, it comes without one.
    completion_imports(1430, seen_path, 1, 12, "Polygon", items, sizeof(items));
    if (strcmp(items, "|") != 0)
    {
        printf("Completion of Polygon: '%s'\n", items);
        fail("A type the file sees completes without an import");
    }

    // The type is warned about with the file to import, since `zc build` does not know it there;
    // not where it is imported, nor where a generic parameter has its name.
    open_document("/tmp/zc_import_type/warned.zc", "fn w(p: Polygon, q: Undeclared) {}\n");
    char *diagnostics = next_diagnostics("warned.zc");
    if (!strstr(diagnostics, "Type 'Polygon' is declared in \\\"a/shapes.zc\\\" and 1 other file, "
                             "which this file does not import") ||
        !strstr(diagnostics, "Unknown type 'Undeclared'"))
    {
        printf("Diagnostics: %s\n", diagnostics);
        fail("A type that only files not imported declare is warned about with the file");
    }
    free(diagnostics);
    const char *quiet[][2] = {
        {"/tmp/zc_import_type/quiet.zc", "import \"a/shapes.zc\"\nfn q(p: Polygon) {}\n"},
        {"/tmp/zc_import_type/generic.zc", "fn same<Polygon>(x: Polygon) -> Polygon {\n"
                                           "    return x;\n"
                                           "}\n"},
    };
    for (size_t i = 0; i < sizeof(quiet) / sizeof(quiet[0]); i++)
    {
        open_document(quiet[i][0], quiet[i][1]);
        diagnostics = next_diagnostics(strrchr(quiet[i][0], '/') + 1);
        if (strstr(diagnostics, "Polygon'"))
        {
            printf("Diagnostics: %s\n", diagnostics);
            fail("A type the file imports, or a generic parameter, is not warned about");
        }
        free(diagnostics);
    }
    printf("PASS: test_import_type_action\n");
}

static void test_imported_trait_after_read_request(void)
{
    printf("Running test_imported_trait_after_read_request...\n");
    // A read-only request (hover) rewinds the arena and forgot every trait registered until then.
    // A file that imports a trait does not parse it again on the next edit (it was imported
    // before), so `k: Kept` was warned about as an unknown type.
    mkdir(C_TEST_DIR, 0755);
    open_document(C_TEST_DIR "/kept_trait.zc", "trait Kept { fn size(self) -> int; }\n");
    const char *path = C_TEST_DIR "/kept_trait_user.zc";
    const char *text = "import \"./kept_trait.zc\";\n"           // Line 0
                       "fn measure(k: Kept) -> int { return 0; }\n"; // Line 1
    open_document(path, text);
    free(wait_for_diagnostics("/kept_trait_user.zc"));
    // On the `import`: a read-only request (a hover on some names is not).
    cJSON_Delete(position_request(1601, "textDocument/hover", path, 0, 0));
    change_document(path, 2, text);
    char *diagnostics = wait_for_diagnostics("/kept_trait_user.zc");
    if (!diagnostics || strstr(diagnostics, "Unknown type 'Kept'"))
    {
        printf("Diagnostics after the edit: %s\n", diagnostics ? diagnostics : "(none)");
        fail("A trait imported before stays known after a read-only request");
    }
    free(diagnostics);
    printf("PASS: test_imported_trait_after_read_request\n");
}

static void test_generic_instance_diagnostics_after_an_edit(void)
{
    printf("Running test_generic_instance_diagnostics_after_an_edit...\n");
    // The error is in the body of a generic instance, not in the file's own declarations.
    // instantiate_function() reuses the copy the first parse made, so the next parse adds no
    // instance above the mark: the check must also typecheck the instances whose body is this
    // file, or the diagnostic disappears after one keystroke.
    mkdir(C_TEST_DIR, 0755);
    const char *path = C_TEST_DIR "/generic_instance.zc";
    const char *text = "fn id<T>(x: T) -> T {\n"           // Line 0
                       "    return x + missing_symbol;\n"  // Line 1
                       "}\n"                               // Line 2
                       "\n"                                // Line 3
                       "fn use_it() -> int {\n"            // Line 4
                       "    return id<int>(1);\n"          // Line 5
                       "}\n";                              // Line 6
    open_document(path, text);
    char *diagnostics = wait_for_diagnostics("/generic_instance.zc");
    if (!diagnostics || !strstr(diagnostics, "Undefined variable 'missing_symbol'"))
    {
        printf("Diagnostics after opening: %s\n", diagnostics ? diagnostics : "(none)");
        fail("A type error inside a generic instance must be reported");
    }
    free(diagnostics);

    const char *edited = "fn id<T>(x: T) -> T {\n"
                         "    return x + missing_symbol;\n"
                         "}\n"
                         "\n"
                         "fn use_it() -> int {\n"
                         "    return id<int>(1);\n"
                         "}\n"
                         "\n"
                         "// edited\n";
    change_document(path, 2, edited);
    diagnostics = wait_for_diagnostics("/generic_instance.zc");
    if (!diagnostics || !strstr(diagnostics, "Undefined variable 'missing_symbol'"))
    {
        printf("Diagnostics after the edit: %s\n", diagnostics ? diagnostics : "(none)");
        fail("A type error inside a generic instance must stay after an edit");
    }
    free(diagnostics);
    printf("PASS: test_generic_instance_diagnostics_after_an_edit\n");
}

static void test_member_hover(void)
{
    printf("Running test_member_hover...\n");
    // A field and a method reached through `.`: hover and go to definition lead to their
    // declarations, through `self` and through a pointer.
    // Line 0: struct Log { count: int; }
    // Line 1: impl Log {
    // Line 2:     fn is_full(self) -> bool { return self.count > 9; }
    // Line 3:     fn add(self) { if self.is_full() { return; } self.count = self.count + 1; }
    // Line 4: }
    // Line 5: fn use_log(l: Log*) -> int { l.add(); return l.count; }
    const char *uri = "file:///tmp/test_member_hover.zc";
    send_request(
        "{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
        "{\"textDocument\": {\"uri\": \"file:///tmp/test_member_hover.zc\", "
        "\"languageId\": \"zenc\", \"version\": 1, \"text\": \"struct Log { count: int; "
        "}\\nimpl Log {\\n    fn is_full(self) -> bool { return self.count > 9; }\\n    fn "
        "add(self) { if self.is_full() { return; } self.count = self.count + 1; }\\n}\\nfn "
        "use_log(l: Log*) -> int { l.add(); return l.count; }\\n\"}}}");
    usleep(100000);
    expect_hover_in(uri, 946, 0, 14, "field count: i32");
    expect_hover_in(uri, 947, 2, 45, "field count: i32");
    expect_hover_in(uri, 948, 3, 28, "fn is_full(self) -> bool");
    expect_hover_in(uri, 949, 5, 32, "fn add(self)");
    expect_hover_in(uri, 950, 5, 49, "field count: i32");
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 951, \"method\": \"textDocument/definition\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_member_hover.zc\"}, "
                 "\"position\": {\"line\": 3, \"character\": 28}}}");
    char *resp = wait_for_response(951);
    if (!resp || !strstr(resp, "\"start\":{\"line\":2,\"character\":7}"))
    {
        printf("Definition response: %s\n", resp ? resp : "(no response)");
        fail("Go to definition on `self.is_full()` leads to the method");
    }
    free(resp);
    printf("PASS: test_member_hover\n");
}

static void test_loop_variable_hover(void)
{
    printf("Running test_loop_variable_hover...\n");
    // The variable of a `for`: declared where it is written, with the type of an element of what
    // it walks, and the counter of a range.
    // Line 0: import "std/vec.zc"
    // Line 1: struct Entry { day: u16; }
    // Line 2: fn walk(v: Vec<Entry>) -> int {
    // Line 3:     let total = 0;
    // Line 4:     for entry in v { total = total + entry.day; }
    // Line 5:     for i in 0..3 { total = total + i; }
    // Line 6:     return total;
    // Line 7: }
    const char *uri = "file:///tmp/test_loop_variable.zc";
    send_request(
        "{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
        "{\"textDocument\": {\"uri\": \"file:///tmp/test_loop_variable.zc\", "
        "\"languageId\": \"zenc\", \"version\": 1, \"text\": \"import \\\"std/vec.zc\\\"\\n"
        "struct Entry { day: u16; }\\nfn walk(v: Vec<Entry>) -> int {\\n    let total = "
        "0;\\n    for entry in v { total = total + entry.day; }\\n    for i in 0..3 { total = "
        "total + i; }\\n    return total;\\n}\\n\"}}}");
    usleep(100000);
    expect_hover_in(uri, 952, 4, 9, "let entry: Entry");
    expect_hover_in(uri, 953, 4, 38, "let entry: Entry");
    expect_hover_in(uri, 954, 5, 8, "let i: i32");
    expect_hover_in(uri, 955, 5, 36, "let i: i32");
    printf("PASS: test_loop_variable_hover\n");
}

static void test_variant_hover(void)
{
    printf("Running test_variant_hover...\n");
    // A variant, where it is declared, built (with and without a payload) and matched, with and
    // without its enum's name.
    // Line 0: enum Value { Hour(int), Nothing }
    // Line 1: fn make() -> Value { return Value::Hour(3); }
    // Line 2: fn none() -> Value { return Value::Nothing; }
    // Line 3: fn kind(v: Value) -> int {
    // Line 4:     match v { Value::Hour(h) => { return h; }, Nothing => { return 0; } }
    // Line 5: }
    const char *uri = "file:///tmp/test_variant_hover.zc";
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_variant_hover.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": \"enum Value { Hour(int), "
                 "Nothing }\\nfn make() -> Value { return Value::Hour(3); }\\nfn none() -> Value { "
                 "return Value::Nothing; }\\nfn kind(v: Value) -> int {\\n    match v { "
                 "Value::Hour(h) => { return h; }, Nothing => { return 0; } }\\n}\\n\"}}}");
    usleep(100000);
    expect_hover_in(uri, 956, 0, 14, "Value::Hour(i32)");
    expect_hover_in(uri, 957, 1, 37, "Value::Hour(i32)");
    expect_hover_in(uri, 958, 2, 37, "Value::Nothing");
    expect_hover_in(uri, 959, 4, 22, "Value::Hour(i32)");
    expect_hover_in(uri, 960, 4, 15, "enum Value");
    expect_hover_in(uri, 961, 4, 47, "Value::Nothing");
    printf("PASS: test_variant_hover\n");
}

static void test_generic_function_hover(void)
{
    printf("Running test_generic_function_hover...\n");
    // A generic function is a template, not a node of the file's AST: its name, its parameters,
    // what its body declares and its calls have hover all the same.
    // Line 0: fn pop_count<T>(n: T) -> int {
    // Line 1:     let count = 0;
    // Line 2:     return count + n;
    // Line 3: }
    // Line 4: fn use_it() -> int { return pop_count<int>(5); }
    const char *uri = "file:///tmp/test_generic_function_hover.zc";
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_generic_function_hover.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": \"fn pop_count<T>(n: T) -> "
                 "int {\\n    let count = 0;\\n    return count + n;\\n}\\nfn use_it() -> int { "
                 "return pop_count<int>(5); }\\n\"}}}");
    usleep(100000);
    expect_hover_in(uri, 962, 0, 4, "fn pop_count<T>(n: T) -> int");
    expect_hover_in(uri, 963, 0, 16, "n: T");
    expect_hover_in(uri, 964, 2, 12, "let count: i32");
    expect_hover_in(uri, 965, 2, 20, "n: T");
    expect_hover_in(uri, 966, 4, 29, "fn pop_count<T>(n: T) -> int");
    printf("PASS: test_generic_function_hover\n");
}

static void test_literal_field_hover(void)
{
    printf("Running test_literal_field_hover...\n");
    // The name of a field in a struct literal is that field, not the value it takes.
    // Line 0: struct Retraction { told: int; day: u16; }
    // Line 1: fn make(told: int) -> Retraction { return Retraction { told: told, day: 1 }; }
    const char *uri = "file:///tmp/test_literal_field_hover.zc";
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_literal_field_hover.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": \"struct Retraction { told: "
                 "int; day: u16; }\\nfn make(told: int) -> Retraction { return Retraction { told: "
                 "told, day: 1 }; }\\n\"}}}");
    usleep(100000);
    expect_hover_in(uri, 967, 1, 56, "field told: i32");
    expect_hover_in(uri, 968, 1, 62, "```zc\\ntold: i32");
    expect_hover_in(uri, 969, 1, 68, "field day: u16");
    printf("PASS: test_literal_field_hover\n");
}

static void test_generic_parameter_hover(void)
{
    printf("Running test_generic_parameter_hover...\n");
    // A generic parameter is declared by its struct, impl or function: each `T` is the one in
    // scope where it is written.
    // Line 0: struct Box<T> { val: T; }
    // Line 1: impl<T> Box<T> { fn get(self) -> T { return self.val; } }
    // Line 2: fn first<U>(a: U, b: U) -> U { return a; }
    const char *path = "/tmp/test_generic_parameter_hover.zc";
    const char *uri = "file:///tmp/test_generic_parameter_hover.zc";
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_generic_parameter_hover.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": \"struct Box<T> { val: T; "
                 "}\\nimpl<T> Box<T> { fn get(self) -> T { return self.val; } }\\nfn first<U>(a: "
                 "U, b: U) -> U { return a; }\\n\"}}}");
    usleep(100000);
    expect_hover_in(uri, 970, 0, 11, "type parameter T");
    expect_hover_in(uri, 971, 0, 21, "type parameter T");
    expect_hover_in(uri, 972, 1, 12, "type parameter T");
    expect_hover_in(uri, 973, 1, 33, "type parameter T");
    expect_hover_in(uri, 974, 2, 27, "type parameter U");
    expect_definition(975, "T of the impl", path, 1, 33, "test_generic_parameter_hover.zc", 1);
    expect_definition(976, "T of the struct", path, 0, 21, "test_generic_parameter_hover.zc", 0);
    expect_definition(977, "U", path, 2, 15, "test_generic_parameter_hover.zc", 2);
    printf("PASS: test_generic_parameter_hover\n");
}

static void test_primitive_hover(void)
{
    printf("Running test_primitive_hover...\n");
    // Every name of a primitive, its aliases too, describes its type and gives its C spelling.
    // Line 0: let a: int = 1;
    // Line 1: let b: int32 = 2;
    // Line 2: let c: c_long = 3;
    const char *uri = "file:///tmp/test_primitive_hover.zc";
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_primitive_hover.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": \"let a: int = 1;\\nlet b: "
                 "int32 = 2;\\nlet c: c_long = 3;\\n\"}}}");
    usleep(100000);
    expect_hover_in(uri, 943, 0, 8, "**int**: 32-bit signed integer. `int32_t` in C.");
    expect_hover_in(uri, 944, 1, 8, "**int32**: 32-bit signed integer. `int32_t` in C.");
    expect_hover_in(uri, 945, 2, 8, "`long` in C.");
    printf("PASS: test_primitive_hover\n");
}

static void test_uri_with_spaces(void)
{
    printf("Running test_uri_with_spaces...\n");
    // A file whose path has spaces: its URI is percent-encoded, both in what the client sends and
    // in what the server answers. On disk it declares `on_disk`; the editor has `in_editor`.
    mkdir("/tmp/zc lsp space", 0755);
    write_file("/tmp/zc lsp space/a b.zc", "fn on_disk() -> int { return 1; }\n");
    const char *uri = "file:///tmp/zc%20lsp%20space/a%20b.zc";
    // Line 0: fn in_editor() -> int { return 2; }
    // Line 1: fn use_it() -> int { return in_editor(); }
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/zc%20lsp%20space/a%20b.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": \"fn in_editor() -> int { "
                 "return 2; }\\nfn use_it() -> int { return in_editor(); }\\n\"}}}");
    usleep(100000);
    expect_hover_in(uri, 940, 0, 4, "fn in_editor() -> int");

    // The definition is given with the URI encoded, as the client sent it.
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 941, \"method\": \"textDocument/definition\", "
                 "\"params\": {\"textDocument\": {\"uri\": "
                 "\"file:///tmp/zc%20lsp%20space/a%20b.zc\"}, "
                 "\"position\": {\"line\": 1, \"character\": 30}}}");
    char *resp = wait_for_response(941);
    if (!resp || !strstr(resp, "\"uri\":\"file:///tmp/zc%20lsp%20space/a%20b.zc\""))
    {
        printf("Definition response: %s\n", resp ? resp : "(no response)");
        fail("A URI with spaces is answered percent-encoded");
    }
    free(resp);

    // Closed, the file is the one on disk again.
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didClose\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/zc%20lsp%20space/a%20b.zc\"}}}");
    usleep(100000);
    expect_hover_in(uri, 942, 0, 4, "fn on_disk() -> int");
    printf("PASS: test_uri_with_spaces\n");
}

static void test_deleted_declarations(void)
{
    printf("Running test_deleted_declarations...\n");
    // What a file no longer declares is no longer offered: completion and signature help read
    // the declarations of each file's last parse, not what the parser registered before.
    // Line 0: struct Kept { v: int; }
    // Line 1: impl Kept { fn vanish(self) -> int { return 1; } }
    // Line 2: fn helper_gone(a: int, b: int) -> int { return a + b; }
    // Line 3: fn main() {
    // Line 4:     let k = Kept { v: 1 };
    // Line 5:     k.
    // Line 6:     helper_gone(1,
    // Line 7: }
    const char *path = C_TEST_DIR "/deleted.zc";
    open_document(path,
                  "struct Kept { v: int; }\nimpl Kept { fn vanish(self) -> int { return 1; } }\n"
                  "fn helper_gone(a: int, b: int) -> int { return a + b; }\nfn main() {\n    "
                  "let k = Kept { v: 1 };\n    k.\n    helper_gone(1, \n}\n");
    if (completion_kind(880, path, 6, 4, "helper_gone") < 0 ||
        completion_kind(881, path, 5, 6, "vanish") < 0)
    {
        fail("Completion offers what the file declares");
    }

    // Lines 1 and 2 are gone: line 3 is `    k.` and line 4 `    helper_gone(1,`.
    send_request(
        "{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didChange\", \"params\": "
        "{\"textDocument\": {\"uri\": \"file://" C_TEST_DIR "/deleted.zc\", \"version\": 2}, "
        "\"contentChanges\": [{\"text\": \"struct Kept { v: int; }\\nfn main() {\\n    let k "
        "= Kept { v: 1 };\\n    k.\\n    helper_gone(1, \\n}\\n\"}]}}");
    usleep(100000);
    if (completion_kind(882, path, 4, 4, "helper_gone") >= 0 ||
        completion_kind(883, path, 3, 6, "vanish") >= 0 ||
        completion_kind(884, path, 3, 6, "v") < 0)
    {
        fail("Completion does not offer what the file no longer declares");
    }
    cJSON *help = position_request(885, "textDocument/signatureHelp", path, 4, 19);
    if (!cJSON_IsNull(cJSON_GetObjectItem(help, "result")))
    {
        fail("Signature help does not answer for a function the file no longer declares");
    }
    cJSON_Delete(help);
    printf("PASS: test_deleted_declarations\n");
}

static void test_keyword_completion(void)
{
    printf("Running test_keyword_completion...\n");
    const char *path = C_TEST_DIR "/keywords.zc";
    // Line 0: (top level)
    // Line 2:     (in the body of main)
    open_document(path, "\nfn main() {\n    \n}\n");
    // Kinds: 3 function, 14 keyword; -1 not offered.
    const struct
    {
        int line;
        const char *label;
        int kind;
    } cases[] = {{2, "match", 14},  {2, "malloc", 3}, {2, "module", -1}, {2, "import", -1},
                 {0, "import", 14}, {0, "if", -1},    {0, "malloc", -1}, {2, "repeat", -1},
                 {2, "unless", -1}, {0, "async", -1}};
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++)
    {
        int kind = completion_kind(870 + (int)c, path, cases[c].line, cases[c].line ? 4 : 0,
                                   cases[c].label);
        if (kind != cases[c].kind)
        {
            printf("Completion of %s on line %d: kind %d, expected %d\n", cases[c].label,
                   cases[c].line, kind, cases[c].kind);
            fail("Completion offers the language's keywords where they start a construct");
        }
    }
    printf("PASS: test_keyword_completion\n");
}

static void test_local_completion(void)
{
    printf("Running test_local_completion...\n");
    const char *path = C_TEST_DIR "/locals.zc";
    // A `let` in the body of a `for ... in` or of a `match` arm is offered there.
    open_document(path, "fn walk(n: int) {\n"
                        "    for i in 0..2 {\n"
                        "        let step = i;\n"
                        "        st\n"
                        "    }\n"
                        "    match n {\n"
                        "        1 => { let chosen = n; ch }\n"
                        "        _ => {}\n"
                        "    }\n"
                        "}\n");
    const struct
    {
        int line;
        int character;
        const char *label;
    } cases[] = {{3, 10, "step"}, {6, 33, "chosen"}};
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++)
    {
        cJSON *response = position_request(860 + (int)c, "textDocument/completion", path,
                                           cases[c].line, cases[c].character);
        cJSON *items = cJSON_GetObjectItem(response, "result");
        int found = 0;
        for (int i = 0; i < cJSON_GetArraySize(items); i++)
        {
            cJSON *label = cJSON_GetObjectItem(cJSON_GetArrayItem(items, i), "label");
            found |= cJSON_IsString(label) && strcmp(label->valuestring, cases[c].label) == 0;
        }
        if (!found)
        {
            printf("Completion at %d:%d without the local %s\n", cases[c].line, cases[c].character,
                   cases[c].label);
            fail("Completion offers the locals of every kind of body");
        }
        cJSON_Delete(response);
    }
    printf("PASS: test_local_completion\n");
}

static void test_member_completion(void)
{
    printf("Running test_member_completion...\n");
    const char *path = C_TEST_DIR "/members.zc";
    open_document(path, "struct Point { x: int; y: int; }\n"
                        "impl Point {\n"
                        "    fn origin() -> Point { return Point { x: 0, y: 0 }; }\n"
                        "    fn len2(self) -> int { return self.x * self.x; }\n"
                        "}\n"
                        "struct Holder<T> { val: T; }\n"
                        "impl Holder<T> {\n"
                        "    fn get(self) -> T { return self.val; }\n"
                        "}\n"
                        "fn main() {\n"
                        "    let p = Point { x: 1, y: 2 };\n"
                        "    let h = Holder<int> { val: 1 };\n"
                        "    p.\n"
                        "    p.le\n"
                        "    Point::\n"
                        "    h.\n"
                        "    Po\n"
                        "    my__h\n"
                        "}\n"
                        "fn my__helper() -> int { return 1; }\n"
                        "enum Mode { On, Off }\n"
                        "fn modes() {\n"
                        "    let m: Mode = Mode::On;\n"
                        "    m.\n"
                        "}\n");
    // Fields and methods after `value.`, also with part of the name typed.
    expect_completion(840, path, 12, 6, "x", 5);
    expect_completion(841, path, 12, 6, "len2", 2);
    expect_no_completion(842, path, 12, 6, "origin");
    expect_completion(843, path, 13, 8, "len2", 2);
    // The functions without `self` after `Type::`.
    expect_completion(844, path, 14, 11, "origin", 3);
    expect_no_completion(845, path, 14, 11, "len2");
    // An instance of a generic takes the methods of its template.
    expect_completion(846, path, 15, 6, "get", 2);
    // Not the C name of a method.
    expect_no_completion(847, path, 16, 6, "Point__len2");
    // A struct and a function by the names they are declared with, `__` included.
    expect_completion(848, path, 16, 6, "Point", 22);
    expect_completion(849, path, 17, 9, "my__helper", 3);
    // The variants of an enum after `value.` are enum members (20), as after `Enum::`.
    expect_completion(850, path, 23, 6, "On", 20);
    printf("PASS: test_member_completion\n");
}

// Completion at (line, character) must offer the field `name` with the C type `type`.
static void expect_field(int id, const char *path, int line, int character, const char *name,
                         const char *type)
{
    cJSON *response = position_request(id, "textDocument/completion", path, line, character);
    cJSON *items = cJSON_GetObjectItem(response, "result");
    const char *detail = NULL;
    for (int i = 0; i < cJSON_GetArraySize(items); i++)
    {
        cJSON *item = cJSON_GetArrayItem(items, i);
        const char *label = cJSON_GetStringValue(cJSON_GetObjectItem(item, "label"));
        if (label && strcmp(label, name) == 0)
        {
            detail = cJSON_GetStringValue(cJSON_GetObjectItem(item, "detail"));
        }
    }
    if (!detail || strcmp(detail, type) != 0)
    {
        printf("Completion at %d:%d: field %s with type %s, expected %s\n", line, character, name,
               detail ? detail : "(none)", type);
        fail("Wrong field of a C struct");
    }
    cJSON_Delete(response);
}

// The fields of a struct from a C header complete after `value.`, in the forms C declares them.
static void test_c_struct_field_completion(void)
{
    printf("Running test_c_struct_field_completion...\n");
    write_c_header_fixtures();
    const char *path = C_TEST_DIR "/fields.zc";
    open_document(path, "//> include: " C_TEST_DIR "/include\n"
                        "import \"fields.h\";\n"
                        "fn main() {\n"
                        "    let s: Shape;\n"
                        "    let f: Figure;\n"
                        "    s.\n"
                        "    s.inner.\n"
                        "    f.\n"
                        "}\n");
    expect_field(850, path, 5, 6, "r", "unsigned char");
    // Several declarators, a pointer and an array.
    expect_field(851, path, 5, 6, "name", "char *");
    expect_field(852, path, 5, 6, "buffer", "char[16]");
    // A bit-field and a function pointer.
    expect_field(853, path, 5, 6, "flag", "unsigned int");
    expect_field(854, path, 5, 6, "callback", "void (*callback)(int code)");
    // The fields of an anonymous union are the struct's own; a named nested struct is one.
    expect_field(855, path, 5, 6, "as_float", "float");
    expect_field(856, path, 5, 6, "nested", "struct");
    expect_no_completion(857, path, 5, 6, "depth");
    expect_field(858, path, 5, 6, "inner", "Inner");
    // Through a field, and through a typedef of another name.
    expect_field(859, path, 6, 12, "v", "float");
    expect_field(860, path, 7, 6, "callback", "void (*callback)(int code)");
    printf("PASS: test_c_struct_field_completion\n");
}

static void write_index_fixture(const char *path, const char *content)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, content, strlen(content)) != (ssize_t)strlen(content))
    {
        fail("Could not write an indexing fixture");
    }
    close(fd);
}

// The server lists the symbols of a file it was never sent only if the workspace scan indexed
// it: `expected` is its symbol, or NULL when the scan must have skipped the file.
static void expect_indexed(int id, const char *root, const char *relative_path,
                           const char *expected)
{
    char json[512];
    snprintf(json, sizeof(json),
             "{\"jsonrpc\": \"2.0\", \"id\": %d, \"method\": \"textDocument/documentSymbol\", "
             "\"params\": {\"textDocument\": {\"uri\": \"file://%s/%s\"}}}",
             id, root, relative_path);
    send_request(json);
    char *response = wait_for_response(id);
    cJSON *parsed = response ? cJSON_Parse(response) : NULL;
    cJSON *name =
        cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(parsed, "result"), 0), "name");
    int indexed = cJSON_IsString(name);
    if (expected ? !indexed || strcmp(name->valuestring, expected) != 0 : indexed)
    {
        printf("%s: expected %s, got %s\n", relative_path, expected ? expected : "not indexed",
               response ? response : "no response");
        fail("The workspace scan did not index or skip the file as expected");
    }
    cJSON_Delete(parsed);
    free(response);
}

static void test_index_gitignore(void)
{
    printf("Running test_index_gitignore...\n");
    const char *directories[] = {"/tmp/zc_lsp_index",
                                 "/tmp/zc_lsp_index/kept",
                                 "/tmp/zc_lsp_index/ignored",
                                 "/tmp/zc_lsp_index/nested",
                                 "/tmp/zc_lsp_index/nested/ignored",
                                 "/tmp/zc_lsp_index/anchored_dir",
                                 "/tmp/zc_lsp_index/nested/anchored_dir"};
    for (size_t i = 0; i < sizeof(directories) / sizeof(directories[0]); i++)
    {
        mkdir(directories[i], 0755);
    }
    write_index_fixture("/tmp/zc_lsp_index/.gitignore", "# generated\n"
                                                        "ignored/\n"
                                                        "*.tmp.zc\n"
                                                        "/anchored_dir\n");
    write_index_fixture("/tmp/zc_lsp_index/kept/k.zc", "fn kept_fn() {}\n");
    write_index_fixture("/tmp/zc_lsp_index/ignored/i.zc", "fn ignored_fn() {}\n");
    write_index_fixture("/tmp/zc_lsp_index/nested/ignored/deep.zc", "fn deep_fn() {}\n");
    write_index_fixture("/tmp/zc_lsp_index/x.tmp.zc", "fn tmp_fn() {}\n");
    write_index_fixture("/tmp/zc_lsp_index/anchored_dir/a.zc", "fn anchored_fn() {}\n");
    write_index_fixture("/tmp/zc_lsp_index/nested/anchored_dir/b.zc",
                        "fn nested_anchored_fn() {}\n");

    // A server of its own, rooted there, which indexes the workspace on `initialized`.
    global_len = 0;
    global_buf[0] = 0;
    start_lsp_server();
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 1000, \"method\": \"initialize\", \"params\": "
                 "{\"rootUri\": \"file:///tmp/zc_lsp_index\"}}");
    free(wait_for_response(1000));
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"initialized\", \"params\": {}}");

    expect_indexed(1001, "/tmp/zc_lsp_index", "kept/k.zc", "kept_fn");
    expect_indexed(1002, "/tmp/zc_lsp_index", "ignored/i.zc", NULL);
    expect_indexed(1003, "/tmp/zc_lsp_index", "nested/ignored/deep.zc", NULL);
    expect_indexed(1004, "/tmp/zc_lsp_index", "x.tmp.zc", NULL);
    expect_indexed(1005, "/tmp/zc_lsp_index", "anchored_dir/a.zc", NULL);
    expect_indexed(1006, "/tmp/zc_lsp_index", "nested/anchored_dir/b.zc", "nested_anchored_fn");

    send_request(
        "{\"jsonrpc\": \"2.0\", \"id\": 1007, \"method\": \"shutdown\", \"params\": null}");
    free(wait_for_response(1007));
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"exit\", \"params\": {}}");
    waitpid(child_pid, NULL, 0);
    printf("PASS: test_index_gitignore\n");
}

static void on_slow_gitignore(int signal_number)
{
    (void)signal_number;
    const char message[] = "TEST FAIL: a .gitignore pattern with many '*' hung the workspace scan\n";
    write(STDERR_FILENO, message, sizeof(message) - 1);
    _exit(1);
}

// A pattern with many `*` is matched in linear time: tried again at every `*`, the name of 60
// `a` below took exponential time, and the scan never ended.
static void test_index_gitignore_many_stars(void)
{
    printf("Running test_index_gitignore_many_stars...\n");
    mkdir("/tmp/zc_lsp_glob", 0755);
    write_index_fixture("/tmp/zc_lsp_glob/.gitignore", "*a*a*a*a*a*a*a*a*a*a*a*a*b.zc\n");
    char long_name[128];
    snprintf(long_name, sizeof(long_name), "/tmp/zc_lsp_glob/%s.zc",
             "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    write_index_fixture(long_name, "fn long_name_fn() {}\n");
    write_index_fixture("/tmp/zc_lsp_glob/aaaaaaaaaaaab.zc", "fn ignored_fn() {}\n");

    signal(SIGALRM, on_slow_gitignore);
    alarm(10);
    global_len = 0;
    global_buf[0] = 0;
    start_lsp_server();
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 1100, \"method\": \"initialize\", \"params\": "
                 "{\"rootUri\": \"file:///tmp/zc_lsp_glob\"}}");
    free(wait_for_response(1100));
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"initialized\", \"params\": {}}");
    expect_indexed(1101, "/tmp/zc_lsp_glob", long_name + strlen("/tmp/zc_lsp_glob/"),
                   "long_name_fn");
    expect_indexed(1102, "/tmp/zc_lsp_glob", "aaaaaaaaaaaab.zc", NULL);
    alarm(0);

    send_request(
        "{\"jsonrpc\": \"2.0\", \"id\": 1103, \"method\": \"shutdown\", \"params\": null}");
    free(wait_for_response(1103));
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"exit\", \"params\": {}}");
    waitpid(child_pid, NULL, 0);
    printf("PASS: test_index_gitignore_many_stars\n");
}

static void on_server_kept_reading(int signal_number)
{
    (void)signal_number;
    const char message[] = "TEST FAIL: the server read a body shorter than its Content-Length\n";
    write(STDERR_FILENO, message, sizeof(message) - 1);
    _exit(1);
}

// A Content-Length past the limit stops the server, also one that does not fit in an int: cut to
// an int, 4294967306 was 10, so the server read the next 10 bytes as the message and the rest
// of the stream as headers.
static void test_content_length_past_int(void)
{
    printf("Running test_content_length_past_int...\n");
    global_len = 0;
    global_buf[0] = 0;
    start_lsp_server();
    const char message[] = "Content-Length: 4294967306\r\n\r\n0123456789";
    if (write(pipe_in[1], message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1))
    {
        fail("Could not write to the server");
    }
    signal(SIGALRM, on_server_kept_reading);
    alarm(10);
    waitpid(child_pid, NULL, 0);
    alarm(0);
    close(pipe_in[1]);
    printf("PASS: test_content_length_past_int\n");
}

static void test_workspace_module_alias(void)
{
    printf("Running test_workspace_module_alias...\n");
    // A module of the workspace is parsed on its own when the workspace is indexed; a file that
    // imports it with an alias names its function through the alias, called or as a value, and
    // gets hover and go to definition for it. The workspace by its real path (on macOS /tmp is a
    // link to /private/tmp): the import finds the module the index parsed, as in a project.
    mkdir("/tmp/zc_lsp_alias_ws", 0755);
    char root[PATH_MAX];
    if (!realpath("/tmp/zc_lsp_alias_ws", root))
    {
        fail("realpath of the workspace failed");
    }
    char geo[PATH_MAX + 16], use[PATH_MAX + 16], uri[PATH_MAX + 32], req[2 * PATH_MAX];
    snprintf(geo, sizeof(geo), "%s/geo.zc", root);
    snprintf(use, sizeof(use), "%s/use.zc", root);
    snprintf(uri, sizeof(uri), "file://%s", use);
    write_index_fixture(geo, "fn helper(x: int) -> int { return x + 1; }\n");
    const char *use_text = "import \"geo.zc\" as geo\n"    // Line 0
                           "fn main() {\n"                 // Line 1
                           "    let h = geo::helper;\n"    // Line 2
                           "    let n = geo::helper(1);\n" // Line 3
                           "}\n";
    write_index_fixture(use, use_text);

    // Started in the workspace, as an editor starts it.
    global_len = 0;
    global_buf[0] = 0;
    lsp_cwd = root;
    start_lsp_server();
    lsp_cwd = NULL;
    snprintf(req, sizeof(req),
             "{\"jsonrpc\": \"2.0\", \"id\": 1200, \"method\": \"initialize\", \"params\": "
             "{\"rootUri\": \"file://%s\"}}",
             root);
    send_request(req);
    free(wait_for_response(1200));
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"initialized\", \"params\": {}}");
    // The workspace indexed first, the module on its own too, as an editor finds it when it opens
    // a file. Asking for a file's symbols before would analyze it ahead of the index.
    usleep(2000000);

    // Opening it analyzes it again, with the module parsed already: the import is not its first.
    open_document(use, use_text);
    usleep(1500000);
    expect_hover_in(uri, 1202, 2, 18, "fn helper(x: int) -> int");
    expect_hover_in(uri, 1203, 3, 18, "fn helper(x: int) -> int");
    snprintf(req, sizeof(req),
             "{\"jsonrpc\": \"2.0\", \"id\": 1204, \"method\": \"textDocument/definition\", "
             "\"params\": {\"textDocument\": {\"uri\": \"%s\"}, "
             "\"position\": {\"line\": 2, \"character\": 18}}}",
             uri);
    send_request(req);
    char *resp = wait_for_response(1204);
    if (!resp || !strstr(resp, "zc_lsp_alias_ws/geo.zc"))
    {
        printf("Definition response: %s\n", resp ? resp : "(no response)");
        fail("Go to definition must lead from geo::helper to the module's function");
    }
    free(resp);

    send_request(
        "{\"jsonrpc\": \"2.0\", \"id\": 1205, \"method\": \"shutdown\", \"params\": null}");
    free(wait_for_response(1205));
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"exit\", \"params\": {}}");
    waitpid(child_pid, NULL, 0);
    printf("PASS: test_workspace_module_alias\n");
}

static void on_missing_progress(int signal_number)
{
    (void)signal_number;
    const char message[] = "TEST FAIL: indexing did not report its progress to the end\n";
    write(STDERR_FILENO, message, sizeof(message) - 1);
    _exit(1);
}

static void test_index_progress(void)
{
    printf("Running test_index_progress...\n");
    mkdir("/tmp/zc_lsp_progress", 0755);
    write_index_fixture("/tmp/zc_lsp_progress/a.zc", "fn a() {}\n");
    write_index_fixture("/tmp/zc_lsp_progress/b.zc", "fn b() {}\n");
    write_index_fixture("/tmp/zc_lsp_progress/c.zc", "fn c() {}\n");

    // A server of its own, for a client that shows work done progress: indexing the workspace
    // on `initialized` creates a progress, reports on it and ends it.
    global_len = 0;
    global_buf[0] = 0;
    start_lsp_server();
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 1100, \"method\": \"initialize\", \"params\": "
                 "{\"rootUri\": \"file:///tmp/zc_lsp_progress\", "
                 "\"capabilities\": {\"window\": {\"workDoneProgress\": true}}}}");
    free(wait_for_response(1100));
    signal(SIGALRM, on_missing_progress);
    alarm(10);
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"initialized\", \"params\": {}}");

    int created = 0;
    int begun = 0;
    int ended = 0;
    while (!ended)
    {
        char *message = read_message();
        if (!message)
        {
            break;
        }
        if (strstr(message, "window/workDoneProgress/create"))
        {
            created = 1;
        }
        else if (strstr(message, "$/progress") && strstr(message, "\"begin\"") &&
                 strstr(message, "0/3 files"))
        {
            begun = 1;
        }
        else if (strstr(message, "$/progress") && strstr(message, "\"end\"") &&
                 strstr(message, "Indexed 3 files"))
        {
            ended = 1;
        }
        free(message);
    }
    alarm(0);
    if (!created || !begun || !ended)
    {
        fail("Indexing must create a progress, begin it with the file count and end it");
    }

    send_request(
        "{\"jsonrpc\": \"2.0\", \"id\": 1101, \"method\": \"shutdown\", \"params\": null}");
    free(wait_for_response(1101));
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"exit\", \"params\": {}}");
    waitpid(child_pid, NULL, 0);
    printf("PASS: test_index_progress\n");
}

static void on_missing_watcher(int signal_number)
{
    (void)signal_number;
    const char message[] = "TEST FAIL: no file watchers registered on initialized\n";
    write(STDERR_FILENO, message, sizeof(message) - 1);
    _exit(1);
}

// Tells the server that `path`, under `root`, was created (1), changed (2) or deleted (3) on disk.
static void file_changed_on_disk(const char *root, const char *path, int type)
{
    char json[PATH_MAX + 256];
    snprintf(json, sizeof(json),
             "{\"jsonrpc\": \"2.0\", \"method\": \"workspace/didChangeWatchedFiles\", \"params\": "
             "{\"changes\": [{\"uri\": \"file://%s/%s\", \"type\": %d}]}}",
             root, path, type);
    send_request(json);
}

// Asks for the workspace symbols named `query` and reads up to the response. Every message the
// server sent before it comes from what it was sent before: the last diagnostics published for
// `file_name` among them go to *diagnostics (NULL if none; the caller frees them), and the
// response is returned.
static char *symbols_after(int id, const char *query, const char *file_name, char **diagnostics)
{
    char json[256];
    snprintf(json, sizeof(json),
             "{\"jsonrpc\": \"2.0\", \"id\": %d, \"method\": \"workspace/symbol\", \"params\": "
             "{\"query\": \"%s\"}}",
             id, query);
    send_request(json);
    char id_text[32];
    snprintf(id_text, sizeof(id_text), "\"id\":%d", id);
    *diagnostics = NULL;
    for (int i = 0; i < 500; i++)
    {
        char *message = read_message();
        if (!message)
        {
            break;
        }
        if (strstr(message, id_text) && !strstr(message, "publishDiagnostics"))
        {
            return message;
        }
        if (strstr(message, "publishDiagnostics") && strstr(message, file_name))
        {
            free(*diagnostics);
            *diagnostics = message;
            continue;
        }
        free(message);
    }
    fail("No response to workspace/symbol");
}

static void test_files_on_disk(void)
{
    printf("Running test_files_on_disk...\n");
    // The files are compared by the path the client gives, and /tmp is a link on macOS: the
    // workspace is given by its real path.
    mkdir("/tmp/zc_lsp_disk", 0755);
    mkdir("/tmp/zc_lsp_disk/build", 0755);
    char root[PATH_MAX];
    if (!realpath("/tmp/zc_lsp_disk", root))
    {
        fail("realpath of the workspace failed");
    }
    char path[PATH_MAX + 64];
    unlink("/tmp/zc_lsp_disk/later.zc");
    unlink("/tmp/zc_lsp_disk/build/generated.zc");
    write_index_fixture("/tmp/zc_lsp_disk/.gitignore", "build/\n");
    write_index_fixture("/tmp/zc_lsp_disk/shape.zc", "struct Shape { n: int; }\n"
                                                     "fn shape_first() -> int { return 1; }\n");

    // A server of its own, for a client that registers file watchers: on `initialized` it asks
    // for the changes on disk of the Zen C files.
    global_len = 0;
    global_buf[0] = 0;
    start_lsp_server();
    char json[PATH_MAX + 256];
    snprintf(json, sizeof(json),
             "{\"jsonrpc\": \"2.0\", \"id\": 1110, \"method\": \"initialize\", \"params\": "
             "{\"rootUri\": \"file://%s\", \"capabilities\": {\"workspace\": "
             "{\"didChangeWatchedFiles\": {\"dynamicRegistration\": true}}}}}",
             root);
    send_request(json);
    free(wait_for_response(1110));
    signal(SIGALRM, on_missing_watcher);
    alarm(10);
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"initialized\", \"params\": {}}");
    int registered = 0;
    while (!registered)
    {
        char *message = read_message();
        if (!message)
        {
            break;
        }
        registered = strstr(message, "\"client/registerCapability\"") &&
                     strstr(message, "\"workspace/didChangeWatchedFiles\"") &&
                     strstr(message, "\"globPattern\":\"**/*.zc\"") &&
                     strstr(message, "\"globPattern\":\"**/*\",\"kind\":4");
        free(message);
    }
    alarm(0);
    if (!registered)
    {
        fail("A client that registers file watchers must be asked to watch the Zen C files");
    }

    snprintf(path, sizeof(path), "%s/shape_user.zc", root);
    open_document(path, "import \"./shape.zc\";\n"
                        "fn use_shape(s: Shape) -> int { return s.n; }\n");
    char *diagnostics = NULL;
    char *symbols = symbols_after(1111, "shape_first", "shape_user.zc", &diagnostics);
    if (!diagnostics || strstr(diagnostics, "Could not find module") ||
        !strstr(symbols, "shape.zc"))
    {
        printf("Diagnostics: %s\nSymbols: %s\n", diagnostics ? diagnostics : "none", symbols);
        fail("The imported file must be found, and its symbols listed");
    }
    free(diagnostics);
    free(symbols);

    // Deleted: the documents that import it say so at once, and its symbols are gone.
    unlink("/tmp/zc_lsp_disk/shape.zc");
    file_changed_on_disk(root, "shape.zc", 3);
    symbols = symbols_after(1112, "shape_first", "shape_user.zc", &diagnostics);
    if (!diagnostics || !strstr(diagnostics, "Could not find module") ||
        strstr(symbols, "shape.zc"))
    {
        printf("Diagnostics: %s\nSymbols: %s\n", diagnostics ? diagnostics : "none", symbols);
        fail("A file deleted on disk must leave the project and its importers");
    }
    free(diagnostics);
    free(symbols);

    // Created again with other contents (a branch checked out and back): the new ones.
    write_index_fixture("/tmp/zc_lsp_disk/shape.zc", "struct Shape { n: int; }\n"
                                                     "fn shape_second() -> int { return 2; }\n");
    file_changed_on_disk(root, "shape.zc", 1);
    symbols = symbols_after(1113, "shape_", "shape_user.zc", &diagnostics);
    if (!diagnostics || strstr(diagnostics, "Could not find module") ||
        !strstr(symbols, "shape_second") || strstr(symbols, "shape_first"))
    {
        printf("Diagnostics: %s\nSymbols: %s\n", diagnostics ? diagnostics : "none", symbols);
        fail("A file created again on disk must come back with its new contents");
    }
    free(diagnostics);
    free(symbols);

    // Imported before it exists, then created: the import finds it.
    snprintf(path, sizeof(path), "%s/later_user.zc", root);
    open_document(path, "import \"./later.zc\";\n"
                        "fn use_later() -> int { return later_value(); }\n");
    symbols = symbols_after(1114, "later_value", "later_user.zc", &diagnostics);
    if (!diagnostics || !strstr(diagnostics, "Could not find module"))
    {
        printf("Diagnostics: %s\n", diagnostics ? diagnostics : "none");
        fail("An import of a file that does not exist yet must fail");
    }
    free(diagnostics);
    free(symbols);
    write_index_fixture("/tmp/zc_lsp_disk/later.zc", "fn later_value() -> int { return 3; }\n");
    file_changed_on_disk(root, "later.zc", 1);
    symbols = symbols_after(1115, "later_value", "later_user.zc", &diagnostics);
    if (!diagnostics || strstr(diagnostics, "Could not find module") ||
        !strstr(symbols, "later.zc"))
    {
        printf("Diagnostics: %s\nSymbols: %s\n", diagnostics ? diagnostics : "none", symbols);
        fail("A file created on disk must be found by the import that waited for it");
    }
    free(diagnostics);
    free(symbols);

    // Created where the workspace scan does not look: not part of the workspace.
    write_index_fixture("/tmp/zc_lsp_disk/build/generated.zc", "fn generated_only() {}\n");
    file_changed_on_disk(root, "build/generated.zc", 1);
    symbols = symbols_after(1116, "generated_only", "later_user.zc", &diagnostics);
    if (strstr(symbols, "generated.zc"))
    {
        printf("Symbols: %s\n", symbols);
        fail("A file created in a directory the .gitignore skips must stay out of the workspace");
    }
    free(diagnostics);
    free(symbols);

    // Deleted with its directory (a branch without it checked out): the documents that imported
    // it say so, though no path on disk leads to it any more.
    mkdir("/tmp/zc_lsp_disk/geo", 0755);
    write_index_fixture("/tmp/zc_lsp_disk/geo/point.zc", "fn point_x() -> int { return 1; }\n");
    file_changed_on_disk(root, "geo/point.zc", 1);
    snprintf(path, sizeof(path), "%s/geo_user.zc", root);
    open_document(path, "import \"./geo/point.zc\";\n"
                        "fn use_point() -> int { return point_x(); }\n");
    symbols = symbols_after(1118, "point_x", "geo_user.zc", &diagnostics);
    if (!diagnostics || strstr(diagnostics, "Could not find module"))
    {
        printf("Diagnostics: %s\n", diagnostics ? diagnostics : "none");
        fail("A file created in a new directory must be found by its import");
    }
    free(diagnostics);
    free(symbols);
    unlink("/tmp/zc_lsp_disk/geo/point.zc");
    rmdir("/tmp/zc_lsp_disk/geo");
    file_changed_on_disk(root, "geo/point.zc", 3);
    symbols = symbols_after(1119, "point_x", "geo_user.zc", &diagnostics);
    if (!diagnostics || !strstr(diagnostics, "Could not find module") ||
        strstr(symbols, "point.zc"))
    {
        printf("Diagnostics: %s\nSymbols: %s\n", diagnostics ? diagnostics : "none", symbols);
        fail("A file deleted with its directory must leave the project and its importers");
    }
    free(diagnostics);
    free(symbols);

    // The same, reported as the directory alone, as an editor reports a directory deleted.
    mkdir("/tmp/zc_lsp_disk/geo", 0755);
    write_index_fixture("/tmp/zc_lsp_disk/geo/point.zc", "fn point_x() -> int { return 1; }\n");
    file_changed_on_disk(root, "geo/point.zc", 1);
    symbols = symbols_after(1120, "point_x", "geo_user.zc", &diagnostics);
    if (!diagnostics || strstr(diagnostics, "Could not find module"))
    {
        printf("Diagnostics: %s\n", diagnostics ? diagnostics : "none");
        fail("A file created again in a new directory must be found by its import");
    }
    free(diagnostics);
    free(symbols);
    unlink("/tmp/zc_lsp_disk/geo/point.zc");
    rmdir("/tmp/zc_lsp_disk/geo");
    file_changed_on_disk(root, "geo", 3);
    symbols = symbols_after(1121, "point_x", "geo_user.zc", &diagnostics);
    if (!diagnostics || !strstr(diagnostics, "Could not find module") ||
        strstr(symbols, "point.zc"))
    {
        printf("Diagnostics: %s\nSymbols: %s\n", diagnostics ? diagnostics : "none", symbols);
        fail("A directory deleted must take its files out of the project and their importers");
    }
    free(diagnostics);
    free(symbols);

    send_request(
        "{\"jsonrpc\": \"2.0\", \"id\": 1117, \"method\": \"shutdown\", \"params\": null}");
    free(wait_for_response(1117));
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"exit\", \"params\": {}}");
    waitpid(child_pid, NULL, 0);
    printf("PASS: test_files_on_disk\n");
}

static void test_generic_instance_diagnostics_after_indexing(void)
{
    printf("Running test_generic_instance_diagnostics_after_indexing...\n");
    // Indexing parses the file and creates the instance without checking it. Opening the
    // document afterwards re-parses it, reuses the instance (no new one above the mark) and must
    // still report the error in its body.
    const char *workspace = "/tmp/zc_lsp_generic_index";
    mkdir(workspace, 0755);
    const char *path = "/tmp/zc_lsp_generic_index/f.zc";
    const char *text = "fn id<T>(x: T) -> T {\n"
                       "    return x + missing_symbol;\n"
                       "}\n"
                       "\n"
                       "fn use_it() -> int {\n"
                       "    return id<int>(1);\n"
                       "}\n";
    write_file(path, text);

    start_lsp_server();
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 1200, \"method\": \"initialize\", \"params\": "
                 "{\"rootUri\": \"file:///tmp/zc_lsp_generic_index\"}}");
    free(wait_for_response(1200));
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"initialized\", \"params\": {}}");
    open_document(path, text);

    char *diagnostics = wait_for_diagnostics("/f.zc");
    if (!diagnostics || !strstr(diagnostics, "Undefined variable 'missing_symbol'"))
    {
        printf("Diagnostics after indexing and opening: %s\n",
               diagnostics ? diagnostics : "(none)");
        fail("A type error inside a generic instance must be reported after indexing");
    }
    free(diagnostics);

    send_request(
        "{\"jsonrpc\": \"2.0\", \"id\": 1201, \"method\": \"shutdown\", \"params\": null}");
    free(wait_for_response(1201));
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"exit\", \"params\": {}}");
    waitpid(child_pid, NULL, 0);
    printf("PASS: test_generic_instance_diagnostics_after_indexing\n");
}

static void test_shutdown(void)
{
    printf("Running test_shutdown...\n");
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 3, \"method\": \"shutdown\", \"params\": {}}");
    char *resp = wait_for_response(3);
    if (resp)
    {
        printf("PASS: test_shutdown\n");
        free(resp);
    }
    else
    {
        printf("PASS: test_shutdown (no response)\n");
    }
}

static void test_completion(void)
{
    printf("Running test_completion...\n");
    int fd = open("/tmp/test_compl.zc", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0)
    {
        // Function with local variable 'local_idx' and argument 'arg_val'
        const char *code = "fn test_func(arg_val: int) { let local_idx = 10; \n    \n }";
        write(fd, code, strlen(code));
        close(fd);
    }

    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_compl.zc\", \"languageId\": "
                 "\"zenc\", \"version\": 1, \"text\": \"fn test_func(arg_val: int) { let local_idx "
                 "= 10; \\n    \\n }\"}}}");
    usleep(100000);

    // Request completion inside the function body
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 10, \"method\": \"textDocument/completion\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_compl.zc\"}, "
                 "\"position\": {\"line\": 1, \"character\": 4}}}");

    char *resp = wait_for_response(10);
    if (!resp)
    {
        printf("WARN: No response for completion.\n");
        return;
    }

    // Check for 'local_idx'
    if (strstr(resp, "local_idx"))
    {
        printf("PASS: test_completion (found local_idx)\n");
    }
    else
    {
        printf("FAIL: test_completion (local_idx not found): %s\n", resp);
        failures++;
    }

    // Check for 'arg_val'
    if (strstr(resp, "arg_val"))
    {
        printf("PASS: test_completion (found arg_val)\n");
    }
    else
    {
        printf("WARN: test_completion (arg_val not found): %s\n", resp);
    }
    free(resp);
}

static void test_struct_completion(void)
{
    printf("Running test_struct_completion...\n");
    int fd = open("/tmp/test_struct.zc", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0)
    {
        const char *code = "struct Point { x: int; y: int; }\n"
                           "fn main() {\n"
                           "    let my_point: Point;\n"
                           "    my_point.\n"
                           "}";
        write(fd, code, strlen(code));
        close(fd);
    }

    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_struct.zc\", \"languageId\": "
                 "\"zenc\", \"version\": 1, \"text\": \"struct Point { x: int; y: int; }\\nfn "
                 "main() {\\n    let my_point: Point;\\n    my_point.\\n}\"}}}");
    usleep(100000);

    // Request completion at 'my_point.' (line 3, character 13)
    // 4 spaces + 8 chars + 1 dot = 13
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 20, \"method\": \"textDocument/completion\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_struct.zc\"}, "
                 "\"position\": {\"line\": 3, \"character\": 13}}}");

    char *resp = wait_for_response(20);
    if (!resp)
    {
        printf("WARN: No response for struct completion.\n");
        return;
    }

    // Check for 'x'
    if (strstr(resp, "\"label\":\"x\""))
    {
        printf("PASS: test_struct_completion (found field x)\n");
    }
    else
    {
        printf("FAIL: test_struct_completion (field x not found): %s\n", resp);
        failures++;
    }
    free(resp);
}

static void test_diagnostics(void)
{
    printf("Running test_diagnostics...\n");
    // Create a file with a syntax error
    // "fn main() { let x: int = ; }" -> Syntax error
    int fd = open("/tmp/test_error.zc", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0)
    {
        const char *code = "fn main() { let x: int = ; }";
        write(fd, code, strlen(code));
        close(fd);
    }

    // Open file - should trigger publishDiagnostics
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_error.zc\", \"languageId\": "
                 "\"zenc\", \"version\": 1, \"text\": \"fn main() { let x: int = ; }\"}}}");

    // Check for notification
    int found = 0;
    // We might get other messages, so loop briefly?
    // But typical server sends it immediately.
    for (int i = 0; i < 5; i++)
    {
        char *msg = read_message();
        if (msg)
        {
            if (strstr(msg, "textDocument/publishDiagnostics") && strstr(msg, "diagnostics"))
            {
                printf("PASS: test_diagnostics (received diagnostics)\n");
                found = 1;
                free(msg);
                break;
            }
            free(msg);
        }
        else
        {
            break;
        }
    }

    if (!found)
    {
        printf("FAIL: test_diagnostics. No diagnostics received.\n");
        failures++;
    }
}

// The server runs the typechecker on a document, as `zc build` does after parsing it: its
// errors and its warnings (type errors in 0.5) show in the editor, only the document's, and an
// edit replaces them.
static void test_typechecker_diagnostics(void)
{
    printf("Running test_typechecker_diagnostics...\n");
    const char *path = "/tmp/zc_lsp_c/typechecked.zc";
    open_document(path, "fn twice(n: int) -> int {\n"
                        "    let n2 = n * 2;\n"
                        "    let n2 = n2;\n"
                        "    return n2;\n"
                        "}\n"
                        "fn name() -> int {\n"
                        "    return \"text\";\n"
                        "}\n");
    char *msg = wait_for_diagnostics("/typechecked.zc");
    if (!msg || !strstr(msg, "'n2' is already declared in this block") ||
        !strstr(msg, "\"severity\":1") || !strstr(msg, "`zc build` will too from 0.6"))
    {
        printf("FAIL: test_typechecker_diagnostics: %s\n", msg ? msg : "(no diagnostics)");
        exit(1);
    }
    free(msg);

    change_document(path, 2, "fn twice(n: int) -> int {\n    let n2 = n * 2;\n    return n2;\n}\n");
    msg = wait_for_diagnostics("/typechecked.zc");
    if (!msg || strstr(msg, "already declared") || strstr(msg, "will too from 0.6"))
    {
        printf("FAIL: test_typechecker_diagnostics after the fix: %s\n",
               msg ? msg : "(no diagnostics)");
        exit(1);
    }
    free(msg);

    // A document that does not parse gets the syntax error only: the typechecker does not run.
    change_document(path, 3, "fn twice(n: int) -> int {\n    let n2 = ;\n    let n2 = n2;\n}\n");
    msg = wait_for_diagnostics("/typechecked.zc");
    if (!msg || strstr(msg, "already declared"))
    {
        printf("FAIL: test_typechecker_diagnostics with a syntax error: %s\n",
               msg ? msg : "(no diagnostics)");
        exit(1);
    }
    free(msg);
    printf("PASS: test_typechecker_diagnostics\n");
}

static void test_diagnostic_hints(void)
{
    printf("Running test_diagnostic_hints...\n");
    // A top-level 'const' is a fatal error with two hints; the published message carries
    // them after the error.
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_hints.zc\", \"languageId\": "
                 "\"zenc\", \"version\": 1, \"text\": \"const LIMIT = 10;\\n\"}}}");

    for (int i = 0; i < 5; i++)
    {
        char *msg = read_message();
        if (!msg)
        {
            break;
        }
        if (strstr(msg, "publishDiagnostics") && strstr(msg, "test_hints.zc"))
        {
            int ok = strstr(msg, "'const' cannot start a top-level declaration") &&
                     strstr(msg, "(Suggestion: For a compile-time constant");
            if (!ok)
            {
                printf("FAIL: test_diagnostic_hints: %s\n", msg);
                exit(1);
            }
            printf("PASS: test_diagnostic_hints\n");
            free(msg);
            return;
        }
        free(msg);
    }
    printf("FAIL: test_diagnostic_hints: no diagnostics for test_hints.zc\n");
    exit(1);
}

static void test_semantic_tokens(void)
{
    printf("Running test_semantic_tokens...\n");
    int fd = open("/tmp/test_semantic.zc", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0)
    {
        // fn hello() { let x = 10; }
        // fn: function (modifier?) or keyword? Actually keyword 'fn'.
        // hello: function
        // let: keyword
        // x: variable
        // 10: number
        const char *code = "fn hello() { let x = 10; }";
        write(fd, code, strlen(code));
        close(fd);
    }

    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_semantic.zc\", \"languageId\": "
                 "\"zenc\", \"version\": 1, \"text\": \"fn hello() { let x = 10; }\"}}}");
    usleep(100000);

    send_request(
        "{\"jsonrpc\": \"2.0\", \"id\": 50, \"method\": \"textDocument/semanticTokens/full\", "
        "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_semantic.zc\"}}}");

    char *resp = wait_for_response(50);
    if (!resp)
    {
        printf("WARN: No response for semantic tokens.\n");
        return;
    }

    // Check for "data" array
    if (strstr(resp, "\"data\":["))
    {
        printf("PASS: test_semantic_tokens (received data)\n");
        // Optional: Check existence of some numbers, e.g. token types
    }
    else
    {
        printf("FAIL: test_semantic_tokens (no data): %s\n", resp);
        failures++;
    }
    free(resp);
}

// The semantic token of type `type` at line:col, or 0. `data` is the LSP's relative encoding:
// five numbers per token, the line and column relative to the previous token.
static int has_token_at(cJSON *data, int line, int col, int type)
{
    int count = cJSON_GetArraySize(data);
    int cur_line = 0;
    int cur_col = 0;
    for (int i = 0; i + 4 < count; i += 5)
    {
        int delta_line = cJSON_GetArrayItem(data, i)->valueint;
        int delta_col = cJSON_GetArrayItem(data, i + 1)->valueint;
        cur_col = delta_line ? delta_col : cur_col + delta_col;
        cur_line += delta_line;
        if (cur_line == line && cur_col == col && cJSON_GetArrayItem(data, i + 3)->valueint == type)
        {
            return 1;
        }
    }
    return 0;
}

static void test_semantic_tokens_whole_file(void)
{
    printf("Running test_semantic_tokens_whole_file...\n");
    // Every declaration of the file, every method of an impl, and what is inside the bodies of
    // `if`, `while` and `for`.
    // Line 0: struct Pair { a: int; b: int; }
    // Line 1: impl Pair { fn left() -> int { return 1; } fn right() -> int { return 2; } }
    // Line 2: fn first() -> int { return 1; }
    // Line 3: fn second(m: int) -> int {
    // Line 4:     let total = 0;
    // Line 5:     if total == 0 { let inside = 2; }
    // Line 6:     while total < 3 { total = total + 1; }
    // Line 7:     for i in 0..2 { let looped = i; }
    // Line 8:     return total;
    // Line 9: }
    send_request(
        "{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
        "{\"textDocument\": {\"uri\": \"file:///tmp/test_semantic_whole.zc\", "
        "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
        "\"struct Pair { a: int; b: int; }\\nimpl Pair { fn left() -> int { return 1; } fn "
        "right() -> int { return 2; } }\\nfn first() -> int { return 1; }\\n"
        "fn second(m: int) -> int {\\n"
        "    let total = 0;\\n    if total == 0 { let inside = 2; }\\n"
        "    while total < 3 { total = total + 1; }\\n"
        "    for i in 0..2 { let looped = i; }\\n    return total;\\n}\\n\"}}}");
    send_request(
        "{\"jsonrpc\": \"2.0\", \"id\": 53, \"method\": \"textDocument/semanticTokens/full\", "
        "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_semantic_whole.zc\"}}}");
    char *resp = wait_for_response(53);
    cJSON *json = resp ? cJSON_Parse(resp) : NULL;
    cJSON *data = cJSON_GetObjectItem(cJSON_GetObjectItem(json, "result"), "data");
    // Types: 0 variable, 1 function, 5 number.
    const int expected[][3] = {{1, 15, 1}, {1, 46, 1}, {2, 3, 1},  {3, 3, 1},
                               {5, 24, 0}, {5, 16, 5}, {6, 10, 0}, {7, 24, 0}};
    for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); i++)
    {
        if (!has_token_at(data, expected[i][0], expected[i][1], expected[i][2]))
        {
            printf("No token of type %d at %d:%d: %s\n", expected[i][2], expected[i][0],
                   expected[i][1], resp ? resp : "(no response)");
            fail("Semantic tokens cover the whole file");
        }
    }
    cJSON_Delete(json);
    free(resp);
    printf("PASS: test_semantic_tokens_whole_file\n");
}

static void test_semantic_keywords(void)
{
    printf("Running test_semantic_keywords...\n");
    // The keywords are the language's: `for` is one, `println` is a function of std/io.
    // Line 0: fn main() {
    // Line 1:     for i in 0..2 { println("x"); }
    // Line 2: }
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_semantic_keywords.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
                 "\"fn main() {\\n    for i in 0..2 { println(\\\"x\\\"); }\\n}\\n\"}}}");
    send_request(
        "{\"jsonrpc\": \"2.0\", \"id\": 54, \"method\": \"textDocument/semanticTokens/full\", "
        "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_semantic_keywords.zc\"}}}");
    char *resp = wait_for_response(54);
    cJSON *json = resp ? cJSON_Parse(resp) : NULL;
    cJSON *data = cJSON_GetObjectItem(cJSON_GetObjectItem(json, "result"), "data");
    // Type 3 is keyword.
    if (!has_token_at(data, 1, 4, 3) || !has_token_at(data, 1, 10, 3) ||
        has_token_at(data, 1, 20, 3))
    {
        printf("Semantic tokens: %s\n", resp ? resp : "(no response)");
        fail("`for` and `in` are keywords and `println` is not");
    }
    cJSON_Delete(json);
    free(resp);
    printf("PASS: test_semantic_keywords\n");
}

static void test_semantic_token_modifiers(void)
{
    printf("Running test_semantic_token_modifiers...\n");
    // Line 0: def LIMIT = 3;
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_semantic_modifiers.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
                 "\"def LIMIT = 3;\\n\"}}}");
    send_request(
        "{\"jsonrpc\": \"2.0\", \"id\": 52, \"method\": \"textDocument/semanticTokens/full\", "
        "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_semantic_modifiers.zc\"}}}");
    char *resp = wait_for_response(52);
    cJSON *json = resp ? cJSON_Parse(resp) : NULL;
    cJSON *data = cJSON_GetObjectItem(cJSON_GetObjectItem(json, "result"), "data");
    // Five numbers per token: line and column (relative to the previous token), length, type and
    // modifiers. A `def` is readonly: index 2 of tokenModifiers, bit 4.
    int def_modifiers = -1;
    int line = 0;
    int col = 0;
    for (int i = 0; i + 4 < cJSON_GetArraySize(data); i += 5)
    {
        int delta_line = cJSON_GetArrayItem(data, i)->valueint;
        int delta_col = cJSON_GetArrayItem(data, i + 1)->valueint;
        col = delta_line ? delta_col : col + delta_col;
        line += delta_line;
        int modifiers = cJSON_GetArrayItem(data, i + 4)->valueint;
        if (line == 0 && col == 4)
        {
            def_modifiers = modifiers;
        }
    }
    if (def_modifiers != 4)
    {
        printf("Modifiers of the def: %d: %s\n", def_modifiers, resp ? resp : "(no response)");
        fail("A def is readonly");
    }
    cJSON_Delete(json);
    free(resp);
    printf("PASS: test_semantic_token_modifiers\n");
}

static void test_semantic_tokens_skip_text(void)
{
    printf("Running test_semantic_tokens_skip_text...\n");
    // A keyword inside a comment or a string is text, not a keyword token (type 3).
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
                 "{\"textDocument\": {\"uri\": \"file:///tmp/test_semantic_text.zc\", "
                 "\"languageId\": \"zenc\", \"version\": 1, \"text\": "
                 "\"fn main() {\\n    // match this\\n    let s = \\\"return if\\\";\\n}\\n\"}}}");
    send_request(
        "{\"jsonrpc\": \"2.0\", \"id\": 51, \"method\": \"textDocument/semanticTokens/full\", "
        "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_semantic_text.zc\"}}}");
    char *resp = wait_for_response(51);
    cJSON *json = resp ? cJSON_Parse(resp) : NULL;
    cJSON *data = cJSON_GetObjectItem(cJSON_GetObjectItem(json, "result"), "data");
    if (!data)
    {
        fail("No semantic tokens for a file with a comment and a string");
    }
    const int keyword = 3;
    if (!has_token_at(data, 0, 0, keyword) || !has_token_at(data, 2, 4, keyword))
    {
        fail("`fn` and `let` must be keyword tokens");
    }
    if (has_token_at(data, 1, 7, keyword) || has_token_at(data, 2, 13, keyword) ||
        has_token_at(data, 2, 20, keyword))
    {
        fail("`match` in a comment and `return if` in a string must not be keyword tokens");
    }
    cJSON_Delete(json);
    free(resp);
    printf("PASS: test_semantic_tokens_skip_text\n");
}

static void test_definition(void)
{
    printf("Running test_definition...\n");
    int fd = open("/tmp/test_def.zc", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0)
    {
        // Line 0: fn target() {}
        // Line 1: fn main() {
        // Line 2:     target();
        // Line 3: }
        const char *code = "fn target() {}\nfn main() {\n    target();\n}";
        write(fd, code, strlen(code));
        close(fd);
    }

    send_request(
        "{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
        "{\"textDocument\": {\"uri\": \"file:///tmp/test_def.zc\", \"languageId\": \"zenc\", "
        "\"version\": 1, \"text\": \"fn target() {}\\nfn main() {\\n    target();\\n}\"}}}");
    usleep(100000);

    // Request definition at line 2, character 6 (start of "target")
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 60, \"method\": \"textDocument/definition\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_def.zc\"}, "
                 "\"position\": {\"line\": 2, \"character\": 6}}}");

    char *resp = wait_for_response(60);
    if (!resp)
    {
        printf("WARN: No response for definition.\n");
        return;
    }

    // Check for correct range (Line 0)
    // Expect: "uri":..., "range": { "start": { "line": 0 ...
    if (strstr(resp, "\"line\":0"))
    {
        printf("PASS: test_definition (found target at line 0)\n");
    }
    else
    {
        printf("FAIL: test_definition (wrong location): %s\n", resp);
        failures++;
    }
    free(resp);
}

static void test_references(void)
{
    printf("Running test_references...\n");
    // Reuse test_def.zc
    // Request references for "target" at line 0
    send_request(
        "{\"jsonrpc\": \"2.0\", \"id\": 70, \"method\": \"textDocument/references\", \"params\": "
        "{\"textDocument\": {\"uri\": \"file:///tmp/test_def.zc\"}, \"position\": {\"line\": 0, "
        "\"character\": 5}, \"context\": {\"includeDeclaration\": true}}}");

    char *resp = wait_for_response(70);
    if (!resp)
    {
        printf("WARN: No response for references.\n");
        return;
    }

    // Check for array result
    // Expect at least 2 refs: line 0 (decl) and line 2 (call)
    // "uri":..., "range": ... "line": 0
    // "uri":..., "range": ... "line": 2
    if (strstr(resp, "\"line\":0") && strstr(resp, "\"line\":2"))
    {
        printf("PASS: test_references (found decl and call)\n");
    }
    else
    {
        printf("FAIL: test_references (missing refs): %s\n", resp);
        failures++;
    }
    free(resp);
}

static void test_rename(void)
{
    printf("Running test_rename...\n");
    // Reuse test_def.zc
    // Rename "target" to "renamed_target"
    send_request(
        "{\"jsonrpc\": \"2.0\", \"id\": 80, \"method\": \"textDocument/rename\", \"params\": "
        "{\"textDocument\": {\"uri\": \"file:///tmp/test_def.zc\"}, \"position\": {\"line\": 0, "
        "\"character\": 5}, \"newName\": \"renamed_target\"}}");

    char *resp = wait_for_response(80);
    if (!resp)
    {
        printf("WARN: No response for rename.\n");
        return;
    }

    // Check for changes
    if (strstr(resp, "changes") && strstr(resp, "renamed_target"))
    {
        printf("PASS: test_rename (received edits)\n");
    }
    else
    {
        printf("FAIL: test_rename (missing edits): %s\n", resp);
        failures++;
    }
    free(resp);
}

static void test_outline(void)
{
    printf("Running test_outline...\n");
    int fd = open("/tmp/test_outline.zc", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0)
    {
        // struct Point { x: i32; y: i32; }
        // fn main() {}
        const char *code = "struct Point { x: i32; y: i32; }\nfn main() {}";
        write(fd, code, strlen(code));
        close(fd);
    }

    send_request(
        "{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
        "{\"textDocument\": {\"uri\": \"file:///tmp/test_outline.zc\", \"languageId\": \"zenc\", "
        "\"version\": 1, \"text\": \"struct Point { x: i32; y: i32; }\\nfn main() {}\"}}}");
    usleep(100000);

    send_request("{\"jsonrpc\": \"2.0\", \"id\": 90, \"method\": \"textDocument/documentSymbol\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_outline.zc\"}}}");

    char *resp = wait_for_response(90);
    if (!resp)
    {
        printf("WARN: No response for outline.\n");
        return;
    }

    // Check for hierarchy or existence
    // Expect "Point", "main". Maybe "x", "y" if improved.
    if (strstr(resp, "Point") && strstr(resp, "main"))
    {
        if (strstr(resp, "\"children\"") || strstr(resp, "\"name\":\"x\""))
        {
            printf("PASS: test_outline (found structure and children/fields)\n"); // Improved
        }
        else
        {
            printf("PASS: test_outline (found top-level only)\n"); // Basic
        }
    }
    else
    {
        printf("FAIL: test_outline (missing symbols): %s\n", resp);
        failures++;
    }
    free(resp);
}

static void test_formatting(void)
{
    printf("Running test_formatting...\n");
    int fd = open("/tmp/test_format.zc", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0)
    {
        const char *code = "fn my_func(a: int) {}\nfn main() {\n  let x = 1;\n    if (x == 1) {\n  "
                           "    my_func(1);\n    }\n}\n";
        write(fd, code, strlen(code));
        close(fd);
    }

    send_request(
        "{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
        "{\"textDocument\": {\"uri\": \"file:///tmp/test_format.zc\", \"languageId\": \"zenc\", "
        "\"version\": 1, \"text\": \"fn my_func(a: int) {}\\nfn main() {\\n  let x = 1;\\n    if "
        "(x == 1) {\\n      "
        "my_func(1);\\n    }\\n}\\n\"}}}");
    usleep(100000);

    send_request("{\"jsonrpc\": \"2.0\", \"id\": 95, \"method\": \"textDocument/formatting\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_format.zc\"}}}");

    char *resp = wait_for_response(95);
    if (resp && strstr(resp, "newText"))
    {
        printf("PASS: test_formatting (received edits)\n");
    }
    else
    {
        printf("FAIL: test_formatting (missing edits): %s\n", resp);
        failures++;
    }
    free(resp);
}

static void test_signature_help(void)
{
    printf("Running test_signature_help...\n");
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 96, \"method\": \"textDocument/signatureHelp\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/test_format.zc\"}, "
                 "\"position\": {\"line\": 4, \"character\": 14}}}"); // Inside my_func(

    char *resp = wait_for_response(96);
    if (resp && strstr(resp, "signatures"))
    {
        printf("PASS: test_signature_help\n");
    }
    else
    {
        printf("FAIL: test_signature_help: %s\n", resp);
        failures++;
    }
    free(resp);
}

static void write_config_fixture(const char *path, const char *content)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, content, strlen(content)) != (ssize_t)strlen(content))
    {
        fail("Could not write a config fixture");
    }
    close(fd);
}

// main.zc imports a library that lives outside the workspace root, so the import resolves only
// through the include_paths of zenc.server.json.
static void test_project_config(void)
{
    printf("Running test_project_config...\n");
    mkdir("/tmp/zc_lsp_config", 0755);
    mkdir("/tmp/zc_lsp_config/ws", 0755);
    mkdir("/tmp/zc_lsp_config/libs", 0755);
    write_config_fixture("/tmp/zc_lsp_config/ws/zenc.server.json",
                         "{\"include_paths\": [\"../libs\"]}\n");
    write_config_fixture("/tmp/zc_lsp_config/libs/mathx.zc",
                         "fn mathx_double(x: int) -> int { return x * 2; }\n");
    const char *main_src = "import \\\"mathx.zc\\\"\\nfn main() { let r = mathx_double(4); }\\n";
    write_config_fixture("/tmp/zc_lsp_config/ws/main.zc",
                         "import \"mathx.zc\"\nfn main() { let r = mathx_double(4); }\n");

    global_len = 0;
    global_buf[0] = 0;
    start_lsp_server();
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 1100, \"method\": \"initialize\", \"params\": "
                 "{\"rootUri\": \"file:///tmp/zc_lsp_config/ws\"}}");
    free(wait_for_response(1100));
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"initialized\", \"params\": {}}");

    char json[1024];
    snprintf(json, sizeof(json),
             "{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
             "{\"textDocument\": {\"uri\": \"file:///tmp/zc_lsp_config/ws/main.zc\", "
             "\"languageId\": \"zenc\", \"version\": 1, \"text\": \"%s\"}}}",
             main_src);
    send_request(json);

    // The diagnostics of main.zc report the import as missing unless include_paths resolved it.
    // A request after didOpen guarantees they were flushed; they arrive before its response.
    send_request(
        "{\"jsonrpc\": \"2.0\", \"id\": 1101, \"method\": \"textDocument/documentSymbol\", "
        "\"params\": {\"textDocument\": {\"uri\": "
        "\"file:///tmp/zc_lsp_config/ws/main.zc\"}}}");
    char *diagnostics = NULL;
    for (int i = 0; i < 50; i++)
    {
        char *msg = read_message();
        if (!msg)
        {
            break;
        }
        if (strstr(msg, "textDocument/publishDiagnostics") &&
            strstr(msg, "zc_lsp_config/ws/main.zc"))
        {
            diagnostics = msg;
        }
        else if (strstr(msg, "\"id\":1101"))
        {
            free(msg);
            break;
        }
        else
        {
            free(msg);
        }
    }
    if (!diagnostics)
    {
        fail("No diagnostics received for main.zc");
    }
    if (strstr(diagnostics, "Could not find module"))
    {
        printf("diagnostics: %s\n", diagnostics);
        fail("An import was not resolved through include_paths of zenc.server.json");
    }
    free(diagnostics);

    send_request(
        "{\"jsonrpc\": \"2.0\", \"id\": 1102, \"method\": \"shutdown\", \"params\": null}");
    free(wait_for_response(1102));
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"exit\", \"params\": {}}");
    waitpid(child_pid, NULL, 0);
    printf("PASS: test_project_config\n");
}

// With `use_gitignore: false` in zenc.server.json, the scan skips only what `exclude` lists.
static void test_index_exclude(void)
{
    printf("Running test_index_exclude...\n");
    const char *directories[] = {"/tmp/zc_lsp_exclude", "/tmp/zc_lsp_exclude/vendor",
                                 "/tmp/zc_lsp_exclude/generated", "/tmp/zc_lsp_exclude/src"};
    for (size_t i = 0; i < sizeof(directories) / sizeof(directories[0]); i++)
    {
        mkdir(directories[i], 0755);
    }
    write_index_fixture("/tmp/zc_lsp_exclude/.gitignore", "vendor/\n");
    write_index_fixture(
        "/tmp/zc_lsp_exclude/zenc.server.json",
        "{\"use_gitignore\": false, \"exclude\": [\"generated/\", \"*.tmp.zc\"]}\n");
    write_index_fixture("/tmp/zc_lsp_exclude/vendor/v.zc", "fn vendor_fn() {}\n");
    write_index_fixture("/tmp/zc_lsp_exclude/generated/g.zc", "fn generated_fn() {}\n");
    write_index_fixture("/tmp/zc_lsp_exclude/x.tmp.zc", "fn tmp_fn() {}\n");
    write_index_fixture("/tmp/zc_lsp_exclude/src/s.zc", "fn src_fn() {}\n");

    global_len = 0;
    global_buf[0] = 0;
    start_lsp_server();
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 1200, \"method\": \"initialize\", \"params\": "
                 "{\"rootUri\": \"file:///tmp/zc_lsp_exclude\"}}");
    free(wait_for_response(1200));
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"initialized\", \"params\": {}}");

    expect_indexed(1201, "/tmp/zc_lsp_exclude", "src/s.zc", "src_fn");
    expect_indexed(1202, "/tmp/zc_lsp_exclude", "vendor/v.zc", "vendor_fn");
    expect_indexed(1203, "/tmp/zc_lsp_exclude", "generated/g.zc", NULL);
    expect_indexed(1204, "/tmp/zc_lsp_exclude", "x.tmp.zc", NULL);

    send_request(
        "{\"jsonrpc\": \"2.0\", \"id\": 1205, \"method\": \"shutdown\", \"params\": null}");
    free(wait_for_response(1205));
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"exit\", \"params\": {}}");
    waitpid(child_pid, NULL, 0);
    printf("PASS: test_index_exclude\n");
}

// A project of its own (no std/ inside, unlike the compiler's tree) imports the stdlib. The
// server must find it where the compiler finds it, not under the workspace root.
static void test_std_import_in_other_project(void)
{
    printf("Running test_std_import_in_other_project...\n");
    mkdir("/tmp/zc_lsp_std", 0755);
    write_config_fixture("/tmp/zc_lsp_std/main.zc",
                         "import \"std/vec.zc\"\nfn main() { let v = Vec<int>::new(); }\n");
    const char *main_src = "import \\\"std/vec.zc\\\"\\nfn main() { let v = Vec<int>::new(); }\\n";

    // An editor starts the server in the workspace, where "./std" does not exist.
    global_len = 0;
    global_buf[0] = 0;
    lsp_cwd = "/tmp/zc_lsp_std";
    start_lsp_server();
    lsp_cwd = NULL;
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 1300, \"method\": \"initialize\", \"params\": "
                 "{\"rootUri\": \"file:///tmp/zc_lsp_std\"}}");
    free(wait_for_response(1300));
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"initialized\", \"params\": {}}");

    char json[1024];
    snprintf(json, sizeof(json),
             "{\"jsonrpc\": \"2.0\", \"method\": \"textDocument/didOpen\", \"params\": "
             "{\"textDocument\": {\"uri\": \"file:///tmp/zc_lsp_std/main.zc\", "
             "\"languageId\": \"zenc\", \"version\": 1, \"text\": \"%s\"}}}",
             main_src);
    send_request(json);

    // As in test_project_config: the diagnostics arrive before the response to this request.
    send_request(
        "{\"jsonrpc\": \"2.0\", \"id\": 1301, \"method\": \"textDocument/documentSymbol\", "
        "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/zc_lsp_std/main.zc\"}}}");
    char *diagnostics = NULL;
    for (int i = 0; i < 50; i++)
    {
        char *msg = read_message();
        if (!msg)
        {
            break;
        }
        if (strstr(msg, "textDocument/publishDiagnostics") && strstr(msg, "zc_lsp_std/main.zc"))
        {
            free(diagnostics);
            diagnostics = msg;
        }
        else if (strstr(msg, "\"id\":1301"))
        {
            free(msg);
            break;
        }
        else
        {
            free(msg);
        }
    }
    if (!diagnostics)
    {
        fail("No diagnostics received for main.zc");
    }
    if (strstr(diagnostics, "Could not find module"))
    {
        printf("diagnostics: %s\n", diagnostics);
        fail("A stdlib import was not resolved in a workspace outside the compiler's tree");
    }
    free(diagnostics);

    // The std is not in this workspace: its definitions are reached all the same (#103).
    // Line 1: fn main() { let v = Vec<int>::new(); }
    expect_hover_in("file:///tmp/zc_lsp_std/main.zc", 1303, 1, 20, "struct Vec");
    expect_hover_in("file:///tmp/zc_lsp_std/main.zc", 1304, 1, 30, "fn new()");
    send_request("{\"jsonrpc\": \"2.0\", \"id\": 1305, \"method\": \"textDocument/definition\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"file:///tmp/zc_lsp_std/main.zc\"}, "
                 "\"position\": {\"line\": 1, \"character\": 20}}}");
    char *definition = wait_for_response(1305);
    if (!definition || !strstr(definition, "std/vec.zc"))
    {
        printf("Definition response: %s\n", definition ? definition : "(no response)");
        fail("Go to definition must reach std/vec.zc from a workspace without it");
    }
    free(definition);

    send_request(
        "{\"jsonrpc\": \"2.0\", \"id\": 1302, \"method\": \"shutdown\", \"params\": null}");
    free(wait_for_response(1302));
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"exit\", \"params\": {}}");
    waitpid(child_pid, NULL, 0);
    printf("PASS: test_std_import_in_other_project\n");
}

// The start character of the range of `location` (a Location, a TextEdit or a diagnostic), or -1.
static int range_start_character(const cJSON *location)
{
    const cJSON *start =
        location ? cJSON_GetObjectItem(cJSON_GetObjectItem(location, "range"), "start") : NULL;
    const cJSON *character = start ? cJSON_GetObjectItem(start, "character") : NULL;
    return cJSON_IsNumber(character) ? character->valueint : -1;
}

// The start characters of the ranges of `items` on `line`, in ascending order: "24" or "24,32".
static void range_characters_on_line(const cJSON *items, int line, char *out, size_t size)
{
    int found[16];
    int count = 0;
    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, items)
    {
        const cJSON *start = cJSON_GetObjectItem(cJSON_GetObjectItem(item, "range"), "start");
        const cJSON *at = start ? cJSON_GetObjectItem(start, "line") : NULL;
        if (cJSON_IsNumber(at) && at->valueint == line && count < 16)
        {
            found[count++] = range_start_character(item);
        }
    }
    qsort(found, (size_t)count, sizeof(int), compare_ints);
    size_t used = 0;
    out[0] = '\0';
    for (int i = 0; i < count && used < size; i++)
    {
        used += (size_t)snprintf(out + used, size - used, i ? ",%d" : "%d", found[i]);
    }
}

static void test_positions_in_utf16(void)
{
    printf("Running test_positions_in_utf16...\n");
    // The protocol counts a column in UTF-16 code units, the server in bytes. Before each name
    // below, a line has `é` (2 bytes, 1 unit), `😀` (4 bytes, 2 units) and `日` (3 bytes, 1
    // unit): 9 bytes that are 4 units, so every column after them is 5 less than its byte.
    write_c_header_fixtures();
    write_file(C_TEST_DIR "/include/wide.h", "/* é😀日 */ int wide_c(void);\n");
    const char *other = C_TEST_DIR "/wide_other.zc";
    open_document(other, "def WIDE = \"é😀日\"; fn wide_other() -> int { return 2; }\n");
    const char *path = C_TEST_DIR "/wide.zc";
    const char *source = "//> include: " C_TEST_DIR "/include\n"                     // Line 0
                         "import \"./wide_other.zc\";\n"                             // Line 1
                         "import \"wide.h\" as wc;\n"                                // Line 2
                         "fn wide_target() -> int { return 1; }\n"                   // Line 3
                         "fn main() {\n"                                             // Line 4
                         "    let s = \"é😀日\"; let seen = wide_target();\n"        // Line 5
                         "    let t = \"é😀日\"; let later = seen + wide_other();\n" // Line 6
                         "    let u = \"é😀日\"; let c = wc::wide_c() + 1;\n"        // Line 7
                         "    let v = \"é\"; let w = seen;\n"                        // Line 8
                         "}\n";
    open_document(path, source);
    usleep(100000);

    // A position the client sends: `wide_target` of line 5 is at unit 31 (byte 36).
    expect_definition(1900, "a name after wide characters", path, 5, 31, "/wide.zc", 3);
    expect_hover(1901, "a name after wide characters", path, 5, 31, "wide_target");
    // Unit 43 is the `)` after it, where nothing is declared; byte 43 is in the name.
    expect_definition(1902, "a column past the name in units", path, 5, 43, NULL, 0);

    // A position the server sends, in another file: `wide_other` is at unit 22 (byte 27) there.
    cJSON *response = position_request(1903, "textDocument/definition", path, 6, 39);
    cJSON *result = cJSON_GetObjectItem(response, "result");
    cJSON *location = cJSON_IsArray(result) ? cJSON_GetArrayItem(result, 0) : result;
    if (range_start_character(location) != 22)
    {
        printf("Definition in another file: %s\n", cJSON_PrintUnformatted(response));
        fail("A definition's column is counted in the text of the file it is in");
    }
    cJSON_Delete(response);

    // In a C header, which the project does not hold: `wide_c` is at unit 15 (byte 20) there.
    response = position_request(1904, "textDocument/definition", path, 7, 32);
    result = cJSON_GetObjectItem(response, "result");
    location = cJSON_IsArray(result) ? cJSON_GetArrayItem(result, 0) : result;
    cJSON *target = location ? cJSON_GetObjectItem(location, "targetSelectionRange") : NULL;
    cJSON *target_start = target ? cJSON_GetObjectItem(target, "start") : NULL;
    int header_character = target_start ? cJSON_GetObjectItem(target_start, "character")->valueint
                                        : range_start_character(location);
    if (header_character != 15)
    {
        printf("Definition in a C header: %s\n", cJSON_PrintUnformatted(response));
        fail("A definition's column in a C header is counted in the header's text");
    }
    cJSON_Delete(response);

    // References and rename: `seen` is declared at unit 24 of line 5 and read at unit 32 of
    // line 6 (bytes 29 and 37), and after a 2-byte character on line 8 (unit 25, byte 26).
    char uri[512];
    snprintf(uri, sizeof(uri), "file://%s", path);
    const char *methods[] = {"references", "rename"};
    for (int i = 0; i < 2; i++)
    {
        char request[1024];
        snprintf(request, sizeof(request),
                 "{\"jsonrpc\": \"2.0\", \"id\": %d, \"method\": \"textDocument/%s\", "
                 "\"params\": {\"textDocument\": {\"uri\": \"%s\"}, "
                 "\"position\": {\"line\": 6, \"character\": 32}, "
                 "\"context\": {\"includeDeclaration\": true}, \"newName\": \"renamed\"}}",
                 1905 + i, methods[i], uri);
        send_request(request);
        char *text = wait_for_response(1905 + i);
        cJSON *json = text ? cJSON_Parse(text) : NULL;
        const cJSON *ranges = json ? cJSON_GetObjectItem(json, "result") : NULL;
        if (i == 1)
        {
            ranges =
                ranges ? cJSON_GetObjectItem(cJSON_GetObjectItem(ranges, "changes"), uri) : NULL;
        }
        char on5[64], on6[64], on8[64];
        range_characters_on_line(ranges, 5, on5, sizeof(on5));
        range_characters_on_line(ranges, 6, on6, sizeof(on6));
        range_characters_on_line(ranges, 8, on8, sizeof(on8));
        if (strcmp(on5, "24") != 0 || strcmp(on6, "32") != 0 || strcmp(on8, "25") != 0)
        {
            printf("%s: at \"%s\", \"%s\" and \"%s\": %s\n", methods[i], on5, on6, on8,
                   text ? text : "(no response)");
            fail("The ranges of references and of a rename are in UTF-16 code units");
        }
        cJSON_Delete(json);
        free(text);
    }

    // Semantic tokens: the second `let` of line 5 is at unit 20 (byte 25). Type 3 is keyword.
    char request[1024];
    snprintf(
        request, sizeof(request),
        "{\"jsonrpc\": \"2.0\", \"id\": 1907, \"method\": \"textDocument/semanticTokens/full\", "
        "\"params\": {\"textDocument\": {\"uri\": \"%s\"}}}",
        uri);
    send_request(request);
    char *tokens = wait_for_response(1907);
    cJSON *tokens_json = tokens ? cJSON_Parse(tokens) : NULL;
    cJSON *data = cJSON_GetObjectItem(cJSON_GetObjectItem(tokens_json, "result"), "data");
    if (!has_token_at(data, 5, 4, 3) || !has_token_at(data, 5, 20, 3) ||
        has_token_at(data, 5, 25, 3))
    {
        printf("Semantic tokens: %s\n", tokens ? tokens : "(no response)");
        fail("A semantic token's column is in UTF-16 code units");
    }
    cJSON_Delete(tokens_json);
    free(tokens);

    // A diagnostic: `later` of line 6, which nothing reads, is at unit 24 (byte 29). The
    // document is sent again to have its diagnostics published again; they arrive before the
    // response to the request sent after it.
    change_document(path, 2, source);
    snprintf(request, sizeof(request),
             "{\"jsonrpc\": \"2.0\", \"id\": 1908, \"method\": \"textDocument/documentSymbol\", "
             "\"params\": {\"textDocument\": {\"uri\": \"%s\"}}}",
             uri);
    send_request(request);
    int reported = -1;
    for (int i = 0; i < 50; i++)
    {
        char *message = read_message();
        if (!message || strstr(message, "\"id\":1908"))
        {
            free(message);
            break;
        }
        cJSON *json = strstr(message, "wide.zc") ? cJSON_Parse(message) : NULL;
        const cJSON *diagnostic = NULL;
        cJSON_ArrayForEach(diagnostic,
                           cJSON_GetObjectItem(cJSON_GetObjectItem(json, "params"), "diagnostics"))
        {
            const cJSON *text = cJSON_GetObjectItem(diagnostic, "message");
            if (cJSON_IsString(text) && strstr(text->valuestring, "'later'"))
            {
                reported = range_start_character(diagnostic);
            }
        }
        cJSON_Delete(json);
        free(message);
    }
    if (reported != 24)
    {
        printf("The diagnostic for `later` is at character %d\n", reported);
        fail("A diagnostic's column is in UTF-16 code units");
    }
    printf("PASS: test_positions_in_utf16\n");
}

int main(void)
{
    // Don't die with a cryptic 141 (SIGPIPE) if the LSP server crashes and
    // closes its pipe; send_request will report a clear failure instead.
    signal(SIGPIPE, SIG_IGN);
    if (!realpath("./zc", zc_path))
    {
        fail("./zc not found: run the LSP tests from the repository root");
    }

    start_lsp_server();
    test_initialize();
    // Early: once the arena outgrows the project, an edit rebuilds it and registers every trait
    // again, which would hide the trait the read-only request forgot.
    test_imported_trait_after_read_request();
    test_generic_instance_diagnostics_after_an_edit();
    test_hover();
    test_hover_signature();
    test_unclosed_include_keeps_server_alive();
    test_position_off_the_line_keeps_server_alive();
    test_unfinished_import_keeps_server_alive();
    test_unclosed_vector_literal_keeps_server_alive();
    test_sizeof_unclosed_generic_keeps_server_alive();
    test_fstring_interpolation_lookup();
    test_hover_parameters();
    test_method_reference();
    test_occurrences_by_scope();
    test_enum_rename();
    test_field_occurrences();
    test_hover_beside_generated_code();
    test_hover_type_names();
    test_hover_module_type_names();
    test_type_path_lookup();
    test_definition_in_other_file();
    test_type_name_lookup();
    test_impl_header_lookup();
    test_generic_impls_keep_server_alive();
    test_completion();
    test_struct_completion();
    test_diagnostics();
    test_diagnostic_hints();
    test_typechecker_diagnostics();
    test_semantic_tokens();
    test_semantic_tokens_skip_text();
    test_semantic_token_modifiers();
    test_semantic_keywords();
    test_semantic_tokens_whole_file();
    test_definition();
    test_declaration();
    test_references();
    test_rename();
    test_outline();
    test_formatting();
    test_signature_help();
    test_definition_partial_code();
    test_references_partial_code();
    test_request_unopened_file();
    test_every_request_answered();
    test_empty_source();
    test_did_change();
    test_type_errors_keep_recursion_depth();
    test_match_arm_without_arrow();
    test_completion_prefix();
    test_unknown_method();
    test_string_id();
    test_workspace_symbol();
    test_variant_constructor_from_other_file();
    test_did_close();
    test_c_header_symbols();
    test_unknown_type_warning();
    test_c_header_reexports();
    test_c_header_completion();
    test_signature_as_written();
    test_signature_of_the_called_function();
    test_member_completion();
    test_local_completion();
    test_keyword_completion();
    test_deleted_declarations();
    test_uri_with_spaces();
    test_primitive_hover();
    test_literal_field_hover();
    test_generic_parameter_hover();
    test_generic_function_hover();
    test_variant_hover();
    test_loop_variable_hover();
    test_member_hover();
    test_qualified_member_completion();
    test_type_position_completion();
    test_literal_field_completion();
    test_scope_completion_trigger();
    test_module_alias_completion();
    test_import_path_completion();
    test_trait_value_completion();
    test_trait_impl_completion();
    test_implement_trait_action();
    test_import_type_action();
    test_type_from_imported_file();
    test_importers_follow_an_edit();
    test_c_struct_field_completion();
    test_positions_in_utf16();
    test_shutdown();
    send_request("{\"jsonrpc\": \"2.0\", \"method\": \"exit\", \"params\": {}}");
    waitpid(child_pid, NULL, 0);
    test_index_gitignore();
    test_index_gitignore_many_stars();
    test_content_length_past_int();
    test_workspace_module_alias();
    test_index_progress();
    test_files_on_disk();
    test_generic_instance_diagnostics_after_indexing();
    test_project_config();
    test_index_exclude();
    test_std_import_in_other_project();
    if (failures > 0)
    {
        fprintf(stderr, "TEST FAIL: %d LSP check(s) failed\n", failures);
        return 1;
    }
    printf("All LSP tests passed!\n");
    return 0;
}

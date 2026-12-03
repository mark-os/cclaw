#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "tool_js.h"
#include "run_tool.h"
#include "qjs_helpers.h"
#include "qjs_llm.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char *JSEVAL_PARAMS_JSON =
    "{\"type\":\"object\",\"properties\":{"
    "\"code\":{\"type\":\"string\",\"description\":\"JavaScript code to execute (inline)\"},"
    "\"filename\":{\"type\":\"string\",\"description\":\"Workspace-relative .qjs file to execute\"},"
    "\"args\":{\"type\":\"object\",\"description\":\"Object bound as `args` in the file (only with filename)\"},"
    "\"timeout\":{\"type\":\"integer\",\"description\":\"Timeout in seconds (default 120, max 600)\"},"
    "\"save_secret\":{\"type\":\"string\",\"description\":\"Capture a credential from this eval's result: NAME (^[A-Z][A-Z0-9_]*$) stores it encrypted and masks it to {{SECRET:NAME}} — the raw value never enters context\"},"
    "\"save_secret_path\":{\"type\":\"string\",\"description\":\"With save_secret: JSON path (e.g. $.token) selecting the credential in a JSON result; omit to capture the whole trimmed result\"}"
    "}}";

#define JSEVAL_MAX_OUTPUT (64 * 1024)

/* js_eval is an EXEC_JS tool: the daemon dispatch builds a blob and the
 * --run-tool broker evals it in-process via qjs_eval_run inside the sandbox.
 * This handler is therefore NOT the production execution path — the dispatcher
 * never calls it for a child runner. It remains as (a) the identity
 * marker js_tool_resolve_request keys on and (b) an uncontained, in-process
 * evaluator for unit tests. No fork, no re-exec — the fork-bomb hazard is gone. */
/* js_eval is an EXEC_JS tool: the daemon dispatch ships pre-extracted params
 * and the --run-tool broker evals in-process via qjs_eval_run inside the
 * sandbox. This function is never executed — it exists as the identity
 * marker js_tool_resolve_request keys on (js_eval vs extension tool). */
char *tool_js_eval_handler(const char *arguments, void *user_data, int *is_error) {
    return tool_sandboxed_stub(arguments, user_data, is_error);
}

int tool_js_eval_register(ToolRegistry *reg, JsEvalCtx *ctx) {
    int rc = tools_register(reg, "js_eval",
                          "Run a script that can fetch URLs (http_request), read and "
                          "write workspace files (fs), and call a model (LLM). Use it "
                          "for any HTTP request, not only for computing: for a JSON API "
                          "it beats web_fetch, because the script parses the response "
                          "and returns only the fields you need instead of putting the "
                          "whole body in the conversation. The language is JavaScript "
                          "in QuickJS (modern JS; no modules, no top-level await). "
                          "Examples:\n"
                          "  var data = fs.readFile('file.json', {parse:'json'});\n"
                          "  var obj = http_request('https://api.example.com/data', {parse:'json'}).body;\n"
                          "  fs.writeFile('out.txt', result); // returns bytes written\n"
                          "http_request(url[, {method, body, body_file, form, file, headers:{Name:Value}, markdownify, timeout, save_to, parse}]) "
                          "is synchronous; returns {status, content_type, headers (lower-cased names), body, error}; "
                          "parse:'json' makes body the parsed value; "
                          "markdownify:true converts an HTML body to markdown; "
                          "timeout is seconds (default 30, max 600). "
                          "The response body is text only: to download an image, PDF or any other "
                          "binary, pass save_to:'<file>' — the bytes go straight to "
                          "that file and you get {status, path, bytes}. To send bytes or files: "
                          "body may be a Uint8Array, body_file:'path' streams a file, and "
                          "form:{k:v} with file:{path} is a multipart upload. "
                          "LLM(prompt[, opts]) runs one completion on YOUR configured "
                          "models (same routing list as your own turns — no key, no URL) "
                          "and returns the text. It is a plain function — compose it: "
                          "map it over items, use it as a filter/classifier, chain "
                          "models; intermediate calls never enter your context, only "
                          "what your code returns does. First arg is a prompt string or "
                          "{messages:[{role,content},...]}. opts: {system, model "
                          "(substring-match a routed model, e.g. 'gemini'), max_tokens, "
                          "temperature, timeout (secs, default 120, max 600), "
                          "images (['photo.jpg'] — image files for the model to look "
                          "at; this is how you see a picture; name a model that can "
                          "see with `model`), "
                          "extra (object merged into the provider request body, e.g. "
                          "{tools:[{google_search:{}}]}), full:true -> {text, model, id, "
                          "status, body}}. Falls through your routing list on failure; "
                          "throws when no routed model matches or every candidate fails. "
                          "File globals: fs.readFile(path) returns the text (whole files up to 2MB; "
                          "{lines:[from,to]} reads only those lines; {bytes:true, offset, length} "
                          "a Uint8Array), "
                          "fs.eachLine(path, fn) calls fn(line, n) per line (return false to stop), "
                          "fs.find(dir, {glob:'*.c', type, maxDepth, limit}) returns "
                          "{entries:[{path,type,size,mtime}], truncated}, "
                          "fs.grep(/regex/ or string, path, {glob, ignoreCase, literal, limit}) "
                          "returns {matches:[{path,line,text}], truncated}, "
                          "fs.writeFile(path, data) writes a string, or the bytes of a "
                          "Uint8Array/ArrayBuffer, and returns bytes written, "
                          "fs.appendFile(path, data), fs.copyFile(from, to), "
                          "fs.rename(from, to), fs.unlink(path), "
                          "fs.mkdir(path, {recursive}), fs.rmdir(path) (empty only), "
                          "fs.exists(path) returns true/false, "
                          "fs.readdir(path) returns [{name,type},...] (up to 5000), "
                          "fs.stat(path) returns {size,isDir,mtime}, fs.cwd() returns string. "
                          "XML.parse(str) parses XML (RSS/Atom/sitemaps) into a "
                          "fast-xml-parser-style object: element names as keys, attributes "
                          "as '@_name', repeated siblings as arrays, text-only elements as "
                          "strings, mixed content under '#text'. "
                          "HTML.toMarkdown(str) converts an HTML page to markdown. "
                          "TextEncoder/TextDecoder (UTF-8), atob/btoa and "
                          "u8.toBase64()/Uint8Array.fromBase64()/toHex()/fromHex() handle bytes; "
                          "crypto.hash/hashFile/hmac (sha256), randomBytes, randomUUID and "
                          "timingSafeEqual sign and verify. "
                          "sleep(ms) waits (throws if ms is more than the time left). "
                          "fs calls are synchronous and throw on error. "
                          "help() lists every global; help('name') gives one's options. "
                          "Heap is 8MB by default (config js_heap_mb): JSON.parse tops out near "
                          "~1MB of text and XML.parse near ~3MB; {parse:'json'} on fs.readFile or "
                          "http_request parses up to twice as much, and big files read in parts. "
                          "Only allow-listed hosts work. "
                          "Inline code returns its last expression; a .qjs file run with "
                          "filename is a function body (args in scope) and must `return`; "
                          "load(path, args) runs another .qjs file that way and returns "
                          "what it returns. "
                          "sqlite(path) opens a SQLite database file in the workspace "
                          "(help('sqlite')). "
                          "Objects and arrays come back as JSON, after anything printed; "
                          "a result over 64KB or 2000 lines keeps its start and end and "
                          "names the call that reads the rest.",
                          JSEVAL_PARAMS_JSON, tool_js_eval_handler, ctx);
    if (rc == 0)  /* sandboxed broker; qjs runs in-process, egress via proxy */
        tools_set_recipe(reg, "js_eval",
                         (ToolRecipe){.runner = EXEC_JS,
                                      .needs_interp = 1, .droppable = 1});
    return rc;
}

/* --- JS-defined tool support (extension-path) --- */

typedef struct {
    char *path;       /* absolute handler .qjs path in the shared store */
    JsEvalCtx *ectx;
} JsToolData;

/* An extension tool runs its handler file in the same forked, sandboxed child
 * as js_eval: build {"filename": <path>, "args": <call args>} and reuse the
 * file-eval path. The handler file is a function body with `args` in scope;
 * what it returns (or printed output) is the result. */
/* Identity marker for extension tools (never executed — see above). */
static char *js_defined_tool_handler(const char *arguments, void *user_data, int *is_error) {
    return tool_sandboxed_stub(arguments, user_data, is_error);
}

static void js_tool_data_free(void *user_data) {
    JsToolData *td = (JsToolData *)user_data;
    if (td) { free(td->path); free(td); }
}

int js_tool_register_ext(ToolRegistry *reg, const char *name,
                         const char *description, const char *parameters_json,
                         const char *path, JsEvalCtx *ectx,
                         const char *policy_json) {
    ToolEntry *existing = tools_lookup(reg, name);
    if (existing) {
        JsToolData *td = (JsToolData *)existing->user_data;
        free(td->path);
        td->path = strdup(path);
        td->ectx = ectx;
        free(existing->description);
        free(existing->parameters_json);
        free(existing->policy_json);
        existing->description = description ? strdup(description) : NULL;
        existing->parameters_json = parameters_json ? strdup(parameters_json) : NULL;
        existing->policy_json = policy_json ? strdup(policy_json) : NULL;
        existing->handler = js_defined_tool_handler;
        existing->recipe = (ToolRecipe){.runner = EXEC_JS};
        return 0;
    }
    JsToolData *td = malloc(sizeof(JsToolData));
    if (!td) return -1;
    td->path = strdup(path);
    td->ectx = ectx;
    if (!td->path) { free(td); return -1; }
    int rc = tools_register(reg, name, description, parameters_json,
                            js_defined_tool_handler, td);
    if (rc == 0) {
        ToolEntry *e = tools_lookup(reg, name);
        if (e) {
            e->free_fn = js_tool_data_free;
            e->policy_json = policy_json ? strdup(policy_json) : NULL;
            e->recipe = (ToolRecipe){.runner = EXEC_JS};
        }
    }
    return rc;
}

/* Resolve a js entry: which JsEvalCtx to sandbox with, and — for an
 * extension tool — the handler .qjs path the child must run. js_eval itself
 * returns *out_path=NULL (the model's own code/filename params drive the
 * eval). No JSON is built here: the dispatch site ships wire params. */
int js_tool_resolve_request(const ToolEntry *te, JsEvalCtx **out_ctx,
                            const char **out_path) {
    if (!te || !out_ctx || !out_path) return -1;
    if (te->handler == tool_js_eval_handler) {
        *out_ctx = (JsEvalCtx *)te->user_data;
        *out_path = NULL;
        return 0;
    }
    JsToolData *td = (JsToolData *)te->user_data;
    if (!td || !td->path) return -1;
    *out_ctx = td->ectx;
    *out_path = td->path;
    return 0;
}

char *tool_js_child_run(const RunToolParsed *q, int *is_error) {
    /* qjs runs in-process in the inner fork, the plan already applied.
     * code/filename/args arrive as pre-extracted wire params; args is an
     * opaque JSON blob QuickJS itself parses. http_request reaches the
     * proxy's decide() through HTTP_PROXY in the namespace, or by dialling
     * the proxy socket itself under NE_CODE; fs.* paths are bind mounts, or
     * pass the path check under FE_CODE. */
    const char *code = run_tool_param_str(q, "code");
    const char *filename = run_tool_param_str(q, "filename");
    if ((!code || !code[0]) && (!filename || !filename[0]))
        return tool_fail(is_error, "error: must provide 'code' or 'filename'");
    if (filename && filename[0]) {
        size_t flen = strlen(filename);
        if (flen < 5 || strcmp(filename + flen - 4, ".qjs") != 0)
            return tool_fail(is_error, "error: filename must end in .qjs");
    }
    const char *args = filename ? run_tool_param_json(q, "args") : NULL;
    /* The owning extension's config, resolved parent-side (this child has no
     * DB) — absent for a plain js_eval call, which then sees an empty one. */
    const char *ext_config = run_tool_param_json(q, "config");
    /* Hand the blob's secrets to http_request's fetch-boundary resolver
     * (placeholders in file bodies / built strings; args were already
     * interpolated in the parent). Borrowed pointers — q outlives eval. */
    JsHostSecret *js_secrets = NULL;
    if (q->secret_count > 0 &&
        (js_secrets = calloc(q->secret_count, sizeof(*js_secrets)))) {
        for (size_t i = 0; i < q->secret_count; i++) {
            js_secrets[i].name  = q->secrets[i].name;
            js_secrets[i].value = q->secrets[i].value;
            js_secrets[i].hosts = q->secrets[i].hosts;
        }
        qjs_host_set_secrets(js_secrets, q->secret_count);
    }
    qjs_host_set_egress(q->host_rules, q->host_count, q->plan.ne,
                        getenv("CCLAW_PROXY_SOCK"));
    /* LLM() reaches the parent's bridge via CCLAW_LLM_SOCK (env, set during
     * sandbox setup from q->llm_sock) — nothing to hand the engine here. */
    char *r = qjs_eval_run(code, filename, args, ext_config, q->timeout, is_error);
    qjs_host_set_secrets(NULL, 0);
    qjs_host_set_egress(NULL, 0, 0, NULL);
    free(js_secrets);
    return r ? r : tool_fail(is_error, "error: js_eval returned null");
}

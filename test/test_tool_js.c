/* js_eval through the in-process child leaf (uncontained, no network). */
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "test_util.h"

/* want == NULL means the result must start with "error:"; prefix means the
 * result need only start with want. The result is what the model reads: an
 * object comes back as JSON, not "[object Object]", and a value JSON cannot
 * show keeps its own string form instead of failing the call. */
static void test_eval_cases(void) {
    static const struct { const char *args; const char *want; int prefix; } cases[] = {
        { "{\"code\":\"1 + 2\"}",               "3", 0 },
        { "{\"code\":\"'hello' + ' world'\"}",  "hello world", 0 },
        { "{\"code\":\"var x = 1\"}",           "undefined", 0 },
        { "{\"code\":\"function(\"}",           NULL, 0 },   /* syntax error */
        { "{\"code\":\"undefined_var.foo\"}",   NULL, 0 },   /* runtime error */
        { "{\"notcode\":\"x\"}",                NULL, 0 },   /* missing code */
        { "{\"code\":\"({a:[1,'x'],b:null})\"}", "{\"a\":[1,\"x\"],\"b\":null}", 0 },
        { "{\"code\":\"[1,2]\"}",               "[1,2]", 0 },
        { "{\"code\":\"new TypeError('bad')\"}", "TypeError: bad", 0 },
        { "{\"code\":\"new Map([[1,2]])\"}",    "[object Map]", 0 },
        { "{\"code\":\"var c={}; c.c=c; c\"}",  "[object Object] (", 1 },  /* cyclic */
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char *r = test_js_eval_run_json(cases[i].args);
        const char *w = cases[i].want;
        int ok = r && (!w ? strncmp(r, "error:", 6) == 0
                       : cases[i].prefix ? strncmp(r, w, strlen(w)) == 0
                       : strcmp(r, w) == 0);
        if (!ok) printf("    row %zu %s got: %s\n", i, cases[i].args, r ? r : "NULL");
        assert(ok);
        free(r);
    }
}

/* An uncaught error says where: the script's own line (a file's, not the
 * wrapper's — the wrapper once shifted every line by one), the source line,
 * and the calling line when thrown inside a function. file != NULL runs the
 * body from a .qjs file with args {}. */
static void test_error_location(void) {
    static const struct { const char *file, *body, *want1, *want2; } cases[] = {
        { NULL, "var a = 1;\\nnull.x", "line 2 col", ": null.x" },
        { NULL, "var a = 1;\\nvar b = ;", "SyntaxError", "line 2 col" },
        { NULL, "function f(){\\n  null.x\\n}\\nf()", "line 2 col", "called from line 4" },
        { "/tmp/test_tool_js_err.qjs", "var a = 1;\nvar b = 2;\nnull.x;\n",
          "test_tool_js_err.qjs line 3 col", ": null.x;" },
        { "/tmp/test_tool_js_err.qjs", "var a = 1;\nvar b = ;\n", "SyntaxError",
          "test_tool_js_err.qjs line 2 col" },
        { "/tmp/test_tool_js_err.qjs", "nope();", "line 1 col 1:", "nope();" },
        { NULL, "fs.readFile('/nonexistent_test_tool_js')",
          "fs.readFile('/nonexistent_test_tool_js'): No such file", "line 1" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char args[512];
        if (cases[i].file) {
            FILE *f = fopen(cases[i].file, "w");
            assert(f);
            fputs(cases[i].body, f);
            fclose(f);
            snprintf(args, sizeof(args), "{\"filename\":\"%s\",\"args\":{}}", cases[i].file);
        } else {
            snprintf(args, sizeof(args), "{\"code\":\"%s\"}", cases[i].body);
        }
        int is_error = 0;
        char *r = test_run_child_status(EXEC_JS, "js_eval", args, NULL, &is_error);
        int ok = r && is_error && strstr(r, cases[i].want1) && strstr(r, cases[i].want2);
        if (!ok) printf("    row %zu got: %s\n", i, r ? r : "NULL");
        assert(ok);
        free(r);
    }
    unlink("/tmp/test_tool_js_err.qjs");
}

/* A file is always a function body, args or not: in the field, js_eval
 * budget_state.qjs with no args failed "return not in a function" while the
 * same file ran with args. Inline code stays a script. */
static void test_file_body(void) {
    static const char *F = "/tmp/test_tool_js_body.qjs";
    static const struct { const char *body, *args, *want; int prefix; } cases[] = {
        { "return 7",                  NULL,          "7", 0 },
        { "return 7",                  "{\"a\":1}",   "7", 0 },
        { "return typeof args",        NULL,          "object", 0 },
        { "return args.a",             "{\"a\":\"x\"}", "x", 0 },
        { "var x = 1;\nx",             NULL,          "undefined (", 1 },  /* hint */
        { "console.log('p')",          NULL,          "p", 0 },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        FILE *f = fopen(F, "w");
        assert(f);
        fputs(cases[i].body, f);
        fclose(f);
        char args[256];
        if (cases[i].args)
            snprintf(args, sizeof(args), "{\"filename\":\"%s\",\"args\":%s}", F, cases[i].args);
        else
            snprintf(args, sizeof(args), "{\"filename\":\"%s\"}", F);
        char *r = test_js_eval_run_json(args);
        const char *w = cases[i].want;
        int ok = r && (cases[i].prefix ? strncmp(r, w, strlen(w)) == 0 : strcmp(r, w) == 0);
        if (!ok) printf("    row %zu got: %s\n", i, r ? r : "NULL");
        assert(ok);
        free(r);
    }
    unlink(F);
    /* Inline code with a top-level return is pointed at the difference. */
    char *r = test_js_eval_run_json("{\"code\":\"return 5\"}");
    assert(r && strncmp(r, "error:", 6) == 0 && strstr(r, "hint"));
    free(r);
}

/* js_eval must dispatch to the sandboxed js child, never run in the parent. */
static void test_register(void) {
    ToolRegistry reg;
    tools_init(&reg);
    assert(tool_js_eval_register(&reg, NULL) == 0);
    ToolEntry *e = tools_lookup(&reg, "js_eval");
    assert(e);
    assert(e->recipe.runner == EXEC_JS);
    tools_free(&reg);
}

/* A failed http_request returns {status:-1, body:"", error} — not a thrown
 * exception. body is always a string so grep-via-JS (.body.match) is safe. */
static void test_http_request_error_returns_object(void) {
    char *r = test_js_eval_run_json(
        "{\"code\":\"var x=http_request('http://127.0.0.1:1/');"
        "JSON.stringify([typeof x,x.body,typeof x.body,!!x.error])\"}");
    assert(r && strncmp(r, "error:", 6) != 0);
    assert(strstr(r, "[\"object\",\"\",\"string\",true]"));
    free(r);
}

int main(void) {
    TEST_INIT();
    printf("test_tool_js:\n");
    RUN(test_eval_cases);
    RUN(test_error_location);
    RUN(test_file_body);
    RUN(test_http_request_error_returns_object);
    RUN(test_register);
    return 0;
}

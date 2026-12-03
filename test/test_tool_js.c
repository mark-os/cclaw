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
    RUN(test_http_request_error_returns_object);
    RUN(test_register);
    return 0;
}

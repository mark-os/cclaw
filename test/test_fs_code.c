/* The shared file layer (src/fs_ops.c) through the real --run-tool child,
 * under the files enforcers a host without namespaces gets — the path check
 * in cclaw's code (FE_CODE), then Landlock (FE_LANDLOCK) — and in the mount
 * namespace (FE_MOUNTNS). A whole-file write goes through a temporary; the
 * case that makes that hard is a file granted alone, whose directory takes
 * no temporary (the path check and Landlock refuse a sibling; in the mount
 * namespace the file is a bind mount on the sandbox's own root). Its own
 * binary: test_sandbox_code is already near make's 20 s limit. */
#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "sandbox.h"
#include "test_run_tool_shell.h"

static char root[64], state[128], db[160], agent_dir[160], ws[200];
static char one[128], alone[160], scratch[128], outside[128];

#define MASK_BARE     "0x4"    /* the loopback proxy only: FE_CODE */
#define MASK_LANDLOCK "0x1c"   /* + Landlock + seccomp: FE_LANDLOCK */

static void put(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    assert(f);
    fputs(text, f);
    fclose(f);
}

static const char *slurp(const char *path) {
    static char buf[128];
    FILE *f = fopen(path, "r");
    if (!f) return "";
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    return buf;
}

static void setup(void) {
    snprintf(root, sizeof(root), "/tmp/cclaw_fc_%d", (int)getpid());
    snprintf(state, sizeof(state), "%s/state", root);
    snprintf(db, sizeof(db), "%s/cclaw.db", state);
    snprintf(agent_dir, sizeof(agent_dir), "%s/agents/A", state);
    snprintf(ws, sizeof(ws), "%s/workspace", agent_dir);
    snprintf(one, sizeof(one), "%s/one", root);
    snprintf(alone, sizeof(alone), "%s/f.txt", one);
    snprintf(scratch, sizeof(scratch), "%s/scratch", root);
    char cmd[1024], p[320];
    snprintf(cmd, sizeof(cmd), "rm -rf %s && mkdir -p %s %s %s", root, ws, one, scratch);
    assert(system(cmd) == 0);
    put(db, "DB\n");
    snprintf(p, sizeof(p), "%s/fifo", ws);         assert(mkfifo(p, 0600) == 0);
    snprintf(p, sizeof(p), "%s/sub", ws);          assert(mkdir(p, 0755) == 0);
    snprintf(p, sizeof(p), "%s/target.txt", ws);   put(p, "old\n");
    snprintf(p, sizeof(p), "%s/link", ws);         assert(symlink("target.txt", p) == 0);
    /* for the walks: a directory and a file outside every root, linked from
     * the workspace, and a link to a directory inside it */
    snprintf(outside, sizeof(outside), "%s/outside", root);
    assert(mkdir(outside, 0755) == 0);
    snprintf(p, sizeof(p), "%s/secret.txt", outside); put(p, "SECRET\n");
    snprintf(p, sizeof(p), "%s/out_dir", ws);      assert(symlink(outside, p) == 0);
    snprintf(cmd, sizeof(cmd), "%s/secret.txt", outside);
    snprintf(p, sizeof(p), "%s/out_file", ws);     assert(symlink(cmd, p) == 0);
    snprintf(p, sizeof(p), "%s/in_dir", ws);       assert(mkdir(p, 0755) == 0);
    snprintf(p, sizeof(p), "%s/in_dir/inner.txt", ws); put(p, "SECRET? no: inside\n");
    snprintf(p, sizeof(p), "%s/in_link", ws);      assert(symlink("in_dir", p) == 0);
    /* for load(): a script outside, linked from the workspace, and one inside */
    snprintf(p, sizeof(p), "%s/secret.qjs", outside); put(p, "return 'SECRET';");
    snprintf(cmd, sizeof(cmd), "%s/secret.qjs", outside);
    snprintf(p, sizeof(p), "%s/out_load.qjs", ws);  assert(symlink(cmd, p) == 0);
    snprintf(p, sizeof(p), "%s/ok.qjs", ws);        put(p, "return 'ok';");
    /* for the write verbs: a link to a file outside that does not exist */
    snprintf(cmd, sizeof(cmd), "%s/new.txt", outside);
    snprintf(p, sizeof(p), "%s/dangle", ws);       assert(symlink(cmd, p) == 0);
}

/* Temporaries left anywhere a write could have put one. */
static int leftovers(void) {
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "ls -A %s %s %s | grep -qE 'part$|^cclaw-save-'", ws, one, scratch);
    return system(cmd) == 0;
}

static RunToolReq plan(ExecRunner runner, const char *tool, const char *row, FilesEnforcer fe) {
    Sandbox c = { .known = 0 };
    snprintf(c.name, sizeof(c.name), "%s", row);
    for (size_t i = 0; i < SANDBOX_SHIPPED_N; i++)
        if (strcmp(SANDBOX_SHIPPED[i].name, row) == 0) c.known = 1, c.lv = SANDBOX_SHIPPED[i].lv;
    static char *writes[1];
    writes[0] = alone;   /* this one file, not its directory */
    c.write_paths = writes;
    c.write_path_count = 1;
    RunToolReq req;
    char why[640];
    assert(run_tool_req_init(&req, runner, tool, &c, ws, NULL, db, why, sizeof(why)) == 0);
    assert(req.plan.fe == fe);
    req.tmp_dir = scratch;
    req.agent_dir = agent_dir;
    req.timeout = 10;
    return req;
}

/* js: what fs.readFile refuses (a FIFO without blocking, a directory), and
 * whole-file writes that keep what a rename would lose — the file granted
 * alone is written, a link stays a link — with no temporary left. */
static void js_rows(const char *row, FilesEnforcer fe) {
    put(alone, "OLD");
    char code[1024];
    snprintf(code, sizeof(code),
        "function m(f){try{return String(f())}catch(e){return e.message}}"
        "[m(()=>fs.readFile('fifo')), m(()=>fs.readFile('sub')),"
        " m(()=>fs.writeFile('%s','NEW')), m(()=>fs.readFile('%s')),"
        " m(()=>fs.writeFile('link','z')), m(()=>fs.writeFile('%s/g.txt','x'))].join('|')",
        alone, alone, one);
    RunToolReq req = plan(EXEC_JS, "js_eval", row, fe);
    ToolWireArg a = { "code", TOOL_ARG_TEXT, code, NULL, 0 };
    req.params = &a;
    req.param_count = 1;
    int status = -1;
    char *r = run_tool_req_full(&req, NULL, &status);
    char lnk[320], g[320];
    snprintf(lnk, sizeof(lnk), "%s/link", ws);
    snprintf(g, sizeof(g), "%s/g.txt", one);
    struct stat st;
    /* In the mount namespace one/ is a mount point on the sandbox's own
     * root: the write lands there and never reaches the host. */
    int ok = r && strstr(r, "fs.readFile('fifo'): not a regular file (a FIFO") &&
             strstr(r, "fs.readFile('sub'): Is a directory|3|NEW|1|") &&
             (fe == FE_MOUNTNS || strstr(r, "g.txt'): outside what this sandbox lets you write")) &&
             access(g, F_OK) != 0 &&
             strcmp(slurp(alone), "NEW") == 0 &&
             lstat(lnk, &st) == 0 && S_ISLNK(st.st_mode) &&
             strcmp(slurp(lnk), "z") == 0 && !leftovers();
    if (!ok) printf("    js (%s): %s\n", row, r ? r : "(null)");
    assert(ok);
    free(r);
}

/* The walks take no link out of the roots: fs.grep never reads the file
 * outside, through a link to it or to its directory, and fs.find and
 * file_find do not list them; a link to a directory inside is followed.
 * Naming the outside directory is refused (in the mount namespace it is not
 * there at all). file_find listed out_file on 680ac69: it stat()ed through
 * links without the path check. */
static void walk_rows(const char *row, FilesEnforcer fe) {
    char code[1024];
    snprintf(code, sizeof(code),
        "function m(f){try{return f()}catch(e){return e.message}}"
        "function p(r){return r.entries.map(function(e){return e.path}).sort().join()}"
        "[m(()=>fs.grep('SECRET', '.').matches.map(function(x){return x.path+':'+x.text}).sort().join()),"
        " m(()=>p(fs.find('.', {glob:'*.txt'}))), m(()=>p(fs.find('.', {glob:'out_*'}))),"
        " m(()=>fs.find('%s')), m(()=>fs.grep('S', '%s/secret.txt'))].join('|')",
        outside, outside);
    RunToolReq req = plan(EXEC_JS, "js_eval", row, fe);
    ToolWireArg a = { "code", TOOL_ARG_TEXT, code, NULL, 0 };
    req.params = &a;
    req.param_count = 1;
    int status = -1;
    char *r = run_tool_req_full(&req, NULL, &status);
    const char *refused = fe == FE_MOUNTNS ? "No such file or directory" : "outside what this sandbox lets you read";
    char want[512];
    snprintf(want, sizeof(want), "in_dir/inner.txt:SECRET? no: inside,in_link/inner.txt:SECRET? no:"
             " inside|in_dir/inner.txt,in_link/inner.txt,target.txt||fs.find('%s'): %s|"
             "fs.grep('%s/secret.txt'): %s", outside, refused, outside, refused);
    int ok = r && status == 0 && strcmp(r, want) == 0;
    if (!ok) printf("    js walks (%s): status=%d %s\n    want %s\n", row, status, r ? r : "(null)", want);
    assert(ok);
    free(r);
    RunToolReq fr = plan(EXEC_FILE, "file_find", row, fe);
    ToolWireArg f[1] = { { "pattern", TOOL_ARG_TEXT, "out_*", NULL, 0 } };
    fr.params = f;
    fr.param_count = 1;
    r = run_tool_req_full(&fr, NULL, &status);
    ok = r && strcmp(r, "No files found matching pattern") == 0;
    if (!ok) printf("    file_find (%s): status=%d %s\n", row, status, r ? r : "(null)");
    assert(ok);
    free(r);
}

/* The verbs that rearrange files work inside (a directory made, filled,
 * renamed, copied, emptied and removed; a copy into the file granted alone)
 * and refuse, leaving the outside as it was, every one aimed outside the
 * roots, and a write through a link to a file outside that does not exist
 * (which would create it). exists says false outside. None of these verbs
 * existed on fd5f21b. */
static void verb_rows(const char *row, FilesEnforcer fe) {
    char code[2400];
    snprintf(code, sizeof(code),
        "function m(f){try{var r=f();return r===undefined?'ok':String(r)}catch(e){return e.message}}"
        "[m(()=>{fs.mkdir('mv/a',{recursive:true});fs.appendFile('mv/a/x','1');"
        "fs.rename('mv/a/x','mv/a/y');fs.copyFile('mv/a/y','mv/z');fs.unlink('mv/a/y');"
        "fs.rmdir('mv/a');fs.unlink('mv/z');fs.rmdir('mv')}), m(()=>fs.copyFile('target.txt','%s')),"
        " m(()=>fs.rename('target.txt','%s/moved.txt')), m(()=>fs.copyFile('target.txt','%s/copy.txt')),"
        " m(()=>fs.unlink('%s/secret.txt')), m(()=>fs.mkdir('%s/d',{recursive:true})),"
        " m(()=>fs.rmdir('%s')), m(()=>fs.appendFile('%s/secret.txt','X')),"
        " m(()=>fs.exists('%s/secret.txt')), m(()=>fs.appendFile('dangle','X')),"
        " m(()=>fs.copyFile('target.txt','dangle'))].join('|')",
        alone, outside, outside, outside, outside, outside, outside, outside);
    RunToolReq req = plan(EXEC_JS, "js_eval", row, fe);
    ToolWireArg a = { "code", TOOL_ARG_TEXT, code, NULL, 0 };
    req.params = &a;
    req.param_count = 1;
    int status = -1;
    char target[320], newf[320];
    snprintf(target, sizeof(target), "%s/target.txt", ws);
    snprintf(newf, sizeof(newf), "%s/new.txt", outside);
    char before[128];
    snprintf(before, sizeof(before), "%s", slurp(target));
    char *r = run_tool_req_full(&req, NULL, &status);
    const char *refused = "outside what this sandbox lets you write";
    char want[2400];
    snprintf(want, sizeof(want), "ok|%zu|fs.rename('target.txt', '%s/moved.txt'): %s|"
             "fs.copyFile('target.txt', '%s/copy.txt'): %s|fs.unlink('%s/secret.txt'): %s|"
             "fs.mkdir('%s/d'): %s|fs.rmdir('%s'): %s|fs.appendFile('%s/secret.txt'): %s|false|"
             "fs.appendFile('dangle'): ", strlen(before), outside, refused, outside, refused,
             outside, refused, outside, refused, outside, refused, outside, refused);
    char sub[320];
    snprintf(sub, sizeof(sub), "%s/d", outside);
    /* In the mount namespace a path outside the roots is on the sandbox's
     * own root: mkdir -p there succeeds and never reaches the host, so only
     * the host is checked. */
    size_t cmp = fe == FE_MOUNTNS ? (size_t)(strchr(strchr(want, '|') + 1, '|') - want)
                                  : strlen(want);
    int ok = r && status == 0 && strncmp(r, want, cmp) == 0 &&
             strstr(r, "|fs.appendFile('dangle'): ") &&
             strstr(r, "|fs.copyFile('target.txt', 'dangle'): ") &&
             strcmp(slurp(alone), before) == 0 && strcmp(slurp(target), before) == 0 &&
             access(newf, F_OK) != 0 && access(sub, F_OK) != 0 && !leftovers();
    char secret[320];
    snprintf(secret, sizeof(secret), "%s/secret.txt", outside);
    ok = ok && strcmp(slurp(secret), "SECRET\n") == 0;
    if (!ok) printf("    js verbs (%s): status=%d %s\n    want %s...\n", row, status,
                    r ? r : "(null)", want);
    assert(ok);
    free(r);
}

/* A byte read takes the same path check and the same refusal of a FIFO as
 * a text read: the file outside, directly or through a link, is never read,
 * and a slice past the end is empty. {bytes:true} did not exist on db9e9f6. */
static void bytes_rows(const char *row, FilesEnforcer fe) {
    char code[1024];
    snprintf(code, sizeof(code),
        "function m(f){try{return String(f())}catch(e){return e.message}}"
        "var B={bytes:true};"
        "[m(()=>fs.readFile('fifo',B)), m(()=>fs.readFile('%s/secret.txt',B)),"
        " m(()=>fs.readFile('out_file',{bytes:true,offset:0,length:3})),"
        " m(()=>fs.readFile('target.txt',{bytes:true,offset:99}).length),"
        " m(()=>fs.readFile('target.txt',B).toHex())].join('|')", outside);
    RunToolReq req = plan(EXEC_JS, "js_eval", row, fe);
    ToolWireArg a = { "code", TOOL_ARG_TEXT, code, NULL, 0 };
    req.params = &a;
    req.param_count = 1;
    int status = -1;
    char *r = run_tool_req_full(&req, NULL, &status);
    char want[512];
    snprintf(want, sizeof(want), "fs.readFile('fifo'): not a regular file (a FIFO, socket or device)|"
             "fs.readFile('%s/secret.txt'): outside what this sandbox lets you read|"
             "fs.readFile('out_file'): outside what this sandbox lets you read|0|7a", outside);   /* js_rows wrote z */
    int ok = r && status == 0 && strcmp(r, want) == 0;
    if (!ok) printf("    js bytes (%s): status=%d %s\n    want %s\n", row, status, r ? r : "(null)", want);
    assert(ok);
    free(r);
}

/* A file http_request sends passes the same path check: one outside, named
 * or through a link, is refused before any connection (the url is never
 * dialled). body_file and file did not exist on 6322a6f. */
static void upload_rows(const char *row, FilesEnforcer fe) {
    char code[1024];
    snprintf(code, sizeof(code),
        "function m(f){try{return String(f())}catch(e){return e.message}}"
        "var U='http://127.0.0.1:9/';"
        "[m(()=>http_request(U,{body_file:'%s/secret.txt'})), m(()=>http_request(U,{file:{path:'out_file'}})),"
        " m(()=>http_request(U,{file:[{path:'target.txt'},{path:'fifo'}]}))].join('|')", outside);
    RunToolReq req = plan(EXEC_JS, "js_eval", row, fe);
    ToolWireArg a = { "code", TOOL_ARG_TEXT, code, NULL, 0 };
    req.params = &a;
    req.param_count = 1;
    int status = -1;
    char *r = run_tool_req_full(&req, NULL, &status);
    char want[512];
    snprintf(want, sizeof(want), "http_request: body_file('%s/secret.txt'): outside what this sandbox"
             " lets you read|http_request: file('out_file'): outside what this sandbox lets you read|"
             "http_request: file('fifo'): not a regular file (a FIFO, socket or device)", outside);
    int ok = r && status == 0 && strcmp(r, want) == 0;
    if (!ok) printf("    js upload (%s): status=%d %s\n    want %s\n", row, status, r ? r : "(null)", want);
    assert(ok);
    free(r);
}

/* crypto.hashFile reads through the same path check: the file outside,
 * named or through a link, is never hashed; a FIFO is refused without
 * blocking. hashFile did not exist on 199f9bc. */
static void hash_rows(const char *row, FilesEnforcer fe) {
    char code[1024];
    snprintf(code, sizeof(code),
        "function m(f){try{return String(f())}catch(e){return e.message}}"
        "[m(()=>crypto.hashFile('sha256','%s/secret.txt')), m(()=>crypto.hashFile('sha256','out_file')),"
        " m(()=>crypto.hashFile('sha256','fifo')), m(()=>crypto.hashFile('sha256','target.txt'))].join('|')",
        outside);
    RunToolReq req = plan(EXEC_JS, "js_eval", row, fe);
    ToolWireArg a = { "code", TOOL_ARG_TEXT, code, NULL, 0 };
    req.params = &a;
    req.param_count = 1;
    int status = -1;
    char *r = run_tool_req_full(&req, NULL, &status);
    char want[640];
    snprintf(want, sizeof(want), "crypto.hashFile('%s/secret.txt'): outside what this sandbox lets you"
             " read|crypto.hashFile('out_file'): outside what this sandbox lets you read|"
             "crypto.hashFile('fifo'): not a regular file (a FIFO, socket or device)|"
             "594e519ae499312b29433b7dd8a97ff068defcba9755b6d5d00e84c524d67b06", outside);   /* "z" */
    int ok = r && status == 0 && strcmp(r, want) == 0;
    if (!ok) printf("    js hashFile (%s): status=%d %s\n    want %s\n", row, status, r ? r : "(null)", want);
    assert(ok);
    free(r);
}

/* load() reads what fs.readFile may and nothing more: a script outside the
 * roots, named or through a link in the workspace, is refused and never
 * runs; one inside runs. load() did not exist on d6669c4. */
static void load_rows(const char *row, FilesEnforcer fe) {
    char code[1024];
    snprintf(code, sizeof(code),
        "function m(f){try{return String(f())}catch(e){return e.message}}"
        "[m(()=>load('%s/secret.qjs')), m(()=>load('out_load.qjs')), m(()=>load('./ok.qjs'))].join('|')",
        outside);
    RunToolReq req = plan(EXEC_JS, "js_eval", row, fe);
    ToolWireArg a = { "code", TOOL_ARG_TEXT, code, NULL, 0 };
    req.params = &a;
    req.param_count = 1;
    int status = -1;
    char *r = run_tool_req_full(&req, NULL, &status);
    char want[512];
    snprintf(want, sizeof(want), "load('%s/secret.qjs'): outside what this sandbox lets you read|"
             "load('out_load.qjs'): outside what this sandbox lets you read|ok", outside);
    int ok = r && status == 0 && strcmp(r, want) == 0;
    if (!ok) printf("    js load (%s): status=%d %s\n    want %s\n", row, status, r ? r : "(null)", want);
    assert(ok);
    free(r);
}

/* file_write and file_edit reach the file granted alone too, and file_read
 * refuses a FIFO without blocking. */
static void file_rows(const char *row, FilesEnforcer fe) {
    put(alone, "OLD");
    static char *edits[] = { "MID", "END" };
    struct { const char *tool, *path, *want, *after; } t[] = {
        { "file_read",  "fifo", "not a regular file", NULL },
        { "file_write", alone,  "wrote 3 bytes",      "MID" },
        { "file_edit",  alone,  "applied 1 edit",     "END" },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        RunToolReq req = plan(EXEC_FILE, t[i].tool, row, fe);
        ToolWireArg a[3] = {
            { "path", TOOL_ARG_TEXT, (char *)t[i].path, NULL, 0 },
            { "content", TOOL_ARG_TEXT, "MID", NULL, 0 },
            { "overwrite", TOOL_ARG_TEXT, "1", NULL, 0 },
        };
        ToolWireArg e[2] = {
            { "path", TOOL_ARG_TEXT, (char *)t[i].path, NULL, 0 },
            { "edits", TOOL_ARG_LIST, NULL, edits, 2 },
        };
        int edit = strcmp(t[i].tool, "file_edit") == 0;
        req.params = edit ? e : a;
        req.param_count = edit ? 2 : strcmp(t[i].tool, "file_read") == 0 ? 1 : 3;
        int status = -1;
        char *r = run_tool_req_full(&req, NULL, &status);
        int ok = r && strstr(r, t[i].want) && status == (t[i].after ? 0 : 1) &&
                 (!t[i].after || strcmp(slurp(alone), t[i].after) == 0) && !leftovers();
        if (!ok) printf("    %s (%s): status=%d %s\n", t[i].tool, row, status, r ? r : "(null)");
        assert(ok);
        free(r);
    }
}

/* Processes still running in the workspace as their working directory: a
 * js child the broker failed to kill would be one. */
static int children_in_ws(void) {
    DIR *d = opendir("/proc");
    assert(d);
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
        char p[300], cwd[512];
        snprintf(p, sizeof(p), "/proc/%s/cwd", e->d_name);
        ssize_t k = readlink(p, cwd, sizeof(cwd) - 1);
        if (k <= 0) continue;
        cwd[k] = '\0';
        n += strcmp(cwd, ws) == 0;
    }
    closedir(d);
    return n;
}

/* The one way a js_eval child still outlives its in-script deadline:
 * rendering the result runs after the deadline is disarmed (so the report
 * and the console read cannot be cut off), and a toJSON that never returns
 * is then stopped only by the broker's own timer. Its kill must come back
 * as the timeout and leave no child behind. Since FIFO reads were refused
 * (ab5452d) nothing else in the tree reaches this path. */
static void broker_kill_row(void) {
    RunToolReq req = plan(EXEC_JS, "js_eval", "basic", FE_CODE);
    req.timeout = 2;   /* in-script deadline at 1 s, broker kill at 2 s */
    ToolWireArg a = { "code", TOOL_ARG_TEXT, "({toJSON: function () { for (;;) {} }})", NULL, 0 };
    req.params = &a;
    req.param_count = 1;
    int status = -1;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    char *r = run_tool_req_full(&req, NULL, &status);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double took = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    int left = children_in_ws();
    int ok = r && status == 1 && strstr(r, "tool timed out (2s") && took >= 1.9 && took < 6 &&
             left == 0;
    if (!ok) printf("    broker kill: status=%d took=%.1fs left=%d %s\n", status, took, left,
                    r ? r : "(null)");
    assert(ok);
    free(r);
}

int main(void) {
    TEST_INIT();
    unsigned host = sandbox_caps(NULL, 0);
    setup();

    setenv("CCLAW_SANDBOX_CAPS_MASK", MASK_BARE, 1);
    printf("  path check (FE_CODE)\n");
    js_rows("basic", FE_CODE);
    file_rows("basic", FE_CODE);
    walk_rows("basic", FE_CODE);
    verb_rows("basic", FE_CODE);
    bytes_rows("basic", FE_CODE);
    upload_rows("basic", FE_CODE);
    hash_rows("basic", FE_CODE);
    load_rows("basic", FE_CODE);
    broker_kill_row();

    if ((host & (SANDBOX_CAP_LANDLOCK | SANDBOX_CAP_SECCOMP)) !=
        (SANDBOX_CAP_LANDLOCK | SANDBOX_CAP_SECCOMP)) {
        printf("  SKIP: this kernel has no Landlock or no seccomp (caps %#x)\n", host);
    } else {
        setenv("CCLAW_SANDBOX_CAPS_MASK", MASK_LANDLOCK, 1);
        printf("  Landlock (FE_LANDLOCK)\n");
        js_rows("basic", FE_LANDLOCK);
        file_rows("basic", FE_LANDLOCK);
        walk_rows("basic", FE_LANDLOCK);
        verb_rows("basic", FE_LANDLOCK);
    }

    if (!(host & SANDBOX_CAP_MOUNTNS)) {
        printf("  SKIP: no user namespaces here, so no mount-namespace rows\n");
    } else {
        unsetenv("CCLAW_SANDBOX_CAPS_MASK");
        printf("  mount namespace (FE_MOUNTNS)\n");
        js_rows("standard", FE_MOUNTNS);
        file_rows("standard", FE_MOUNTNS);
        walk_rows("standard", FE_MOUNTNS);
        verb_rows("standard", FE_MOUNTNS);
    }

    char cmd[128];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    assert(system(cmd) == 0);
    return 0;
}

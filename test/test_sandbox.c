/* The sandbox planner (specs/sandbox.md): (row, runner, host
 * capabilities) → the enforcer for each level, or a refusal. Pure, no
 * namespaces needed. Every refusal rule has a row; a plan that would be
 * weaker than its level is the bug this guards against. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "sandbox.h"
#include "test_util.h"

#define NS   (SANDBOX_CAP_MOUNTNS | SANDBOX_CAP_NETNS | SANDBOX_CAP_SHIM)
#define BARE SANDBOX_CAP_SHIM   /* a Linux host without user namespaces */
#define LL   (BARE | SANDBOX_CAP_LANDLOCK | SANDBOX_CAP_SECCOMP)  /* ... with 5.13+ */
#define ALL  (NS | LL)
#define LLNS (LL | SANDBOX_CAP_NETNS)  /* a network namespace, no mount namespace */
#define LLN  (LL | SANDBOX_CAP_NOTIF)  /* no namespaces, 5.19+: connect() interception */
#define T    1                         /* transparent */

static Sandbox row(const char *name) {
    Sandbox c = { .known = 0 };
    snprintf(c.name, sizeof(c.name), "%s", name);
    for (size_t i = 0; i < SANDBOX_SHIPPED_N; i++)
        if (strcmp(SANDBOX_SHIPPED[i].name, name) == 0) {
            c.known = 1;
            c.lv = SANDBOX_SHIPPED[i].lv;
        }
    return c;
}

#define OK(fe, ne) fe, ne, 0, NULL
#define OKT(fe, ne) fe, ne, T, NULL
#define NO(word)   FE_NONE, NE_NONE, 0, word

static void test_plan_table(void) {
    static const struct {
        const char *row; FilesLevel files; NetLevel net;  /* row NULL: use files/net */
        ExecRunner r; unsigned caps;
        FilesEnforcer fe; NetEnforcer ne; int transparent; const char *refusal;
    } t[] = {
        /* With namespaces: the shipped rows run as they always have. */
        { "standard", 0, 0, EXEC_SHELL, NS, OK(FE_MOUNTNS, NE_NETNS) },
        { "standard", 0, 0, EXEC_JS,    NS, OK(FE_MOUNTNS, NE_NETNS) },
        { "standard", 0, 0, EXEC_FILE,  NS, OK(FE_MOUNTNS, NE_NETNS) },
        { "offline",  0, 0, EXEC_SHELL, NS, OK(FE_MOUNTNS, NE_NETNS) },
        { "basic",    0, 0, EXEC_SHELL, NS, OK(FE_MOUNTNS, NE_NETNS) },
        /* Strongest first: Landlock and seccomp change nothing there. */
        { "standard", 0, 0, EXEC_SHELL, ALL, OK(FE_MOUNTNS, NE_NETNS) },
        { "offline",  0, 0, EXEC_SHELL, ALL, OK(FE_MOUNTNS, NE_NETNS) },
        { "basic",    0, 0, EXEC_SHELL, ALL, OK(FE_MOUNTNS, NE_NETNS) },
        { "basic",    0, 0, EXEC_JS,    ALL, OK(FE_MOUNTNS, NE_NETNS) },
        { "none",     0, 0, EXEC_SHELL, NS, OK(FE_NONE, NE_NONE) },
        { "none",     0, 0, EXEC_JS,    NS, OK(FE_NONE, NE_NONE) },
        /* files private needs the mount namespace for every runner. */
        { "standard", 0, 0, EXEC_FILE,  BARE, NO("user namespaces") },
        { "standard", 0, 0, EXEC_JS,    BARE, NO("user namespaces") },
        { "offline",  0, 0, EXEC_SHELL, BARE, NO("user namespaces") },
        { "standard", 0, 0, EXEC_SHELL, 0,    NO("user namespaces") },
        { "standard", 0, 0, EXEC_FILE,  LL,   NO("user namespaces") },
        { "offline",  0, 0, EXEC_SHELL, LLNS, NO("user namespaces") },
        /* files confined without the mount namespace: Landlock for every
         * runner (file and js keep the path check too); without Landlock,
         * file and js keep it in code and the shell refuses. */
        { "basic",    0, 0, EXEC_SHELL, LL,   OK(FE_LANDLOCK, NE_ENV) },
        { "basic",    0, 0, EXEC_FILE,  LL,   OK(FE_LANDLOCK, NE_NONE) },
        { "basic",    0, 0, EXEC_JS,    LL,   OK(FE_LANDLOCK, NE_CODE) },
        { "basic",    0, 0, EXEC_FILE,  BARE, OK(FE_CODE, NE_NONE) },
        { "basic",    0, 0, EXEC_JS,    BARE, OK(FE_CODE, NE_CODE) },
        { "basic",    0, 0, EXEC_JS,    0,    OK(FE_CODE, NE_CODE) },
        { "basic",    0, 0, EXEC_SHELL, BARE, NO("Landlock") },
        { "basic",    0, 0, EXEC_SHELL, 0,    NO("Landlock") },
        { "basic",    0, 0, EXEC_SHELL, SANDBOX_CAP_LANDLOCK | SANDBOX_CAP_SECCOMP, NO("advisory") },
        /* Landlock comes with a seccomp filter refusing ptrace, which the
         * child cannot install without seccomp: there Landlock is not an
         * enforcer, so file and js fall to the path check and the shell is
         * refused (it used to be planned, then die with exit 126). */
        { "basic",    0, 0, EXEC_SHELL, BARE | SANDBOX_CAP_LANDLOCK, NO("seccomp") },
        { "basic",    0, 0, EXEC_FILE,  BARE | SANDBOX_CAP_LANDLOCK, OK(FE_CODE, NE_NONE) },
        { "basic",    0, 0, EXEC_JS,    BARE | SANDBOX_CAP_LANDLOCK, OK(FE_CODE, NE_CODE) },
        /* The observer row without namespaces: Landlock + seccomp; neither
         * alone keeps it for the shell. */
        { NULL, FILES_CONFINED, NET_NONE, EXEC_SHELL, LL,   OK(FE_LANDLOCK, NE_SECCOMP) },
        { NULL, FILES_CONFINED, NET_NONE, EXEC_SHELL, BARE | SANDBOX_CAP_LANDLOCK, NO("seccomp") },
        { NULL, FILES_CONFINED, NET_NONE, EXEC_SHELL, BARE | SANDBOX_CAP_SECCOMP,  NO("Landlock") },
        { NULL, FILES_CONFINED, NET_NONE, EXEC_JS,    LL,   OK(FE_LANDLOCK, NE_CODE) },
        { NULL, FILES_CONFINED, NET_FIREWALLED, EXEC_SHELL, LL,   NO("firewalled") },
        { NULL, FILES_CONFINED, NET_FIREWALLED, EXEC_SHELL, LLNS, OK(FE_LANDLOCK, NE_NETNS) },
        { NULL, FILES_CONFINED, NET_DIRECT,  EXEC_SHELL, LL,   OK(FE_LANDLOCK, NE_NONE) },
        /* Network with no mount namespace: js in code; the shell gets a
         * network namespace of its own, else (none only) seccomp, else is
         * refused — except advisory, which is the proxy variables, when the
         * backend has the loopback proxy at all. */
        { NULL, FILES_OPEN, NET_FIREWALLED, EXEC_JS,    BARE, OK(FE_NONE, NE_CODE) },
        { NULL, FILES_OPEN, NET_NONE,    EXEC_JS,    BARE, OK(FE_NONE, NE_CODE) },
        { NULL, FILES_OPEN, NET_NONE,    EXEC_FILE,  BARE, OK(FE_NONE, NE_NONE) },
        { NULL, FILES_OPEN, NET_FIREWALLED, EXEC_SHELL, BARE, NO("firewalled") },
        { NULL, FILES_OPEN, NET_FIREWALLED, EXEC_SHELL, LL,   NO("firewalled") },
        { NULL, FILES_OPEN, NET_FIREWALLED, EXEC_SHELL, NS,   OK(FE_NONE, NE_NETNS) },
        { NULL, FILES_OPEN, NET_NONE,    EXEC_SHELL, ALL,  OK(FE_NONE, NE_NETNS) },
        { NULL, FILES_OPEN, NET_NONE,    EXEC_SHELL, BARE | SANDBOX_CAP_SECCOMP, OK(FE_NONE, NE_SECCOMP) },
        { NULL, FILES_OPEN, NET_NONE,    EXEC_SHELL, BARE, NO("seccomp") },
        { NULL, FILES_OPEN, NET_ADVISORY, EXEC_SHELL, ALL, OK(FE_NONE, NE_ENV) },
        { NULL, FILES_OPEN, NET_ADVISORY, EXEC_SHELL, BARE, OK(FE_NONE, NE_ENV) },
        { NULL, FILES_OPEN, NET_ADVISORY, EXEC_SHELL, 0,   NO("advisory") },
        /* With connect() interception: the namespace's shell is also
         * transparent (never offline's, never js or file tools); without a
         * namespace it is the enforcer for firewalled and advisory, and needs
         * the loopback proxy. */
        { "standard", 0, 0, EXEC_SHELL, ALL | SANDBOX_CAP_NOTIF, OKT(FE_MOUNTNS, NE_NETNS) },
        { "basic",    0, 0, EXEC_SHELL, ALL | SANDBOX_CAP_NOTIF, OKT(FE_MOUNTNS, NE_NETNS) },
        { "standard", 0, 0, EXEC_JS,    ALL | SANDBOX_CAP_NOTIF, OK(FE_MOUNTNS, NE_NETNS) },
        { "offline",  0, 0, EXEC_SHELL, ALL | SANDBOX_CAP_NOTIF, OK(FE_MOUNTNS, NE_NETNS) },
        { NULL, FILES_OPEN, NET_FIREWALLED, EXEC_SHELL, LLNS | SANDBOX_CAP_NOTIF, OKT(FE_NONE, NE_NETNS) },
        { "basic-firewalled", 0, 0, EXEC_SHELL, LLN, OK(FE_LANDLOCK, NE_NOTIF) },
        { "basic-firewalled", 0, 0, EXEC_SHELL, LL,  NO("5.19") },
        { "basic-firewalled", 0, 0, EXEC_JS,    LLN, OK(FE_LANDLOCK, NE_CODE) },
        { "basic",    0, 0, EXEC_SHELL, LLN, OK(FE_LANDLOCK, NE_NOTIF) },
        { "basic",    0, 0, EXEC_FILE,  LLN, OK(FE_LANDLOCK, NE_NONE) },
        { NULL, FILES_OPEN, NET_FIREWALLED, EXEC_SHELL, BARE | SANDBOX_CAP_SECCOMP | SANDBOX_CAP_NOTIF, OK(FE_NONE, NE_NOTIF) },
        { NULL, FILES_OPEN, NET_FIREWALLED, EXEC_SHELL, SANDBOX_CAP_SECCOMP | SANDBOX_CAP_NOTIF, NO("firewalled") },
        { NULL, FILES_OPEN, NET_NONE,       EXEC_SHELL, LLN, OK(FE_NONE, NE_SECCOMP) },
        /* The namespace cannot be direct. */
        { NULL, FILES_CONFINED, NET_DIRECT, EXEC_JS, NS,   NO("direct") },
        { NULL, FILES_CONFINED, NET_DIRECT, EXEC_JS, BARE, OK(FE_CODE, NE_NONE) },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        Sandbox c = t[i].row ? row(t[i].row)
            : (Sandbox){ .name = "custom", .known = 1, .lv = { t[i].files, t[i].net, 0, 0 } };
        SandboxPlan p;
        char why[640];
        int rc = sandbox_plan(&c, t[i].r, t[i].caps, &p, why, sizeof(why));
        int ok = t[i].refusal
            ? rc != 0 && strstr(why, t[i].refusal) && strstr(why, c.name)
            : rc == 0 && p.fe == t[i].fe && p.ne == t[i].ne && p.transparent == t[i].transparent &&
              p.lv.files == c.lv.files && p.lv.net == c.lv.net &&
              p.lv.nproc == c.lv.nproc && p.lv.cpu_sec == c.lv.cpu_sec;
        if (!ok) printf("    row %zu: rc=%d fe=%d ne=%d t=%d %s\n", i, rc, p.fe, p.ne,
                        p.transparent, why);
        assert(ok);
    }
}

/* A refusal names a shipped sandbox this host can keep for the runner,
 * found by the same rules; an unknown name is refused outright, never read
 * as a default. */
static void test_refusal_names_alternative(void) {
    char why[640];
    SandboxPlan p;
    Sandbox std = row("standard");
    assert(sandbox_plan(&std, EXEC_JS, BARE, &p, why, sizeof(why)) != 0);
    assert(strstr(why, "'basic-firewalled'"));
    assert(sandbox_plan(&std, EXEC_SHELL, BARE, &p, why, sizeof(why)) != 0);
    assert(strstr(why, "'none'"));

    static const char *unknown[] = { "", "trusted", "host", "restricted", "STANDARD" };
    for (size_t i = 0; i < sizeof(unknown) / sizeof(unknown[0]); i++) {
        Sandbox u = row(unknown[i]);
        assert(sandbox_plan(&u, EXEC_FILE, NS, &p, why, sizeof(why)) != 0);
        assert(strstr(why, "not a row"));
    }

    assert(sandbox_suggest(NS) && strcmp(sandbox_suggest(NS), "standard") == 0);
    assert(sandbox_suggest(BARE) && strcmp(sandbox_suggest(BARE), "none") == 0);
    assert(sandbox_suggest(LL) && strcmp(sandbox_suggest(LL), "basic") == 0);
    assert(sandbox_suggest(LLN) && strcmp(sandbox_suggest(LLN), "basic-firewalled") == 0);
    assert(sandbox_plan(&std, EXEC_SHELL, LL, &p, why, sizeof(why)) != 0);
    assert(strstr(why, "'basic'"));
    Sandbox basic = row("basic");
    assert(sandbox_keepable(&basic, NS) && !sandbox_keepable(&basic, BARE));
    assert(sandbox_keepable(&basic, LL));
}

int main(void) {
    TEST_INIT();
    RUN(test_plan_table);
    RUN(test_refusal_names_alternative);
    return 0;
}

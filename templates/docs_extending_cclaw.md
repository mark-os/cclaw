---
name: extending-cclaw
description: How to author CClaw extensions — manifest format, tool/skill/channel components, the draft → promote → publish → attach lifecycle, and QuickJS handler contracts.
---

# Extending CClaw

You can add new tools, skills, channels, and even agents to CClaw by
authoring an **extension**: a directory bundle in your workspace containing an
`extension.json` manifest plus handler files. Code lives in files; the database
stores only definitions and paths.

## Lifecycle

1. **Draft** — write the bundle under `workspace/extensions/<name>/`. Test tool
   handlers with `js_eval` first.
2. **Promote** (`extension_promote {name, bundle_dir}`) — validates the
   manifest and parks an operator approval enumerating what the bundle adds
   ("adds 2 tools, 1 skill…"). On approval it is installed into the shared
   store and its components registered. Your drafts never auto-promote.
3. **Publish** (`extension_publish`) — makes an installed extension attachable
   by other agents. You must own the extension. It is not a baseline grant:
   the default agent has it, other agents request it with `request_config`,
   and a grant of it can carry an approval gate (the `agent_approval_tools`
   config key).
4. **Attach** (`extension_attach`) — links an agent to a published extension
   (or one it owns) through a row in `agent_extensions`. Attached extensions
   load at agent startup (tools registered, skills indexed). Attaching never
   grants authority: the extension's tools still need the agent's own grants.

## Manifest (`extension.json`)

```json
{
  "name": "my-ext",
  "version": "0.1.0",
  "tools": [
    { "name": "weather_get", "description": "…",
      "parameters": { "type": "object", "properties": { "city": {"type": "string"} } },
      "handler": "tools/weather.qjs" }
  ],
  "skills":  [ "skills/my-skill" ],
  "scripts": [ { "name": "cleanup", "handler": "scripts/cleanup.qjs" } ],
  "hooks":   [ { "event": "Stop", "handler": "hooks/settled.qjs" } ],
  "config":  [ { "key": "api_base", "default": "https://…", "description": "…",
                 "secret": false, "required": false } ],
  "channel": { "type": "…", "handler": "channel.qjs" },
  "agents":  [ { "name": "Scout", "sandbox": "offline", "…": "…" } ]
}
```

A tool handler runs under the call's `timeout` argument (seconds, capped at
600); without one, under the schema's `properties.timeout.default` if the
tool declares it (`"timeout": {"type": "integer", "default": 60}`), else 120.
A script still running near the end of it is stopped with an `execution
timed out` error that keeps what it printed and names its line; `http_request`
and `LLM()` timeouts are cut to the time left in the call.

All handler paths are bundle-relative; no `..`, no absolute paths. `config[]`
keys register as `<name>.<key>` in the config registry. `agents[]` entries use
the agent-definition schema (see the creating-agents skill); an entry whose name
already exists is skipped, never overwritten. A `hooks[]` entry runs its handler
when its `event` happens in a session of an agent the extension is attached to:

- `Stop` — a top-level turn ended with an answer (after the reply is out);
- `SubagentStop` — the same, in a sub-agent's session;
- `ContextThreshold` — an iteration ended (no call in flight) with the session
  over its trim threshold; `args.context` carries `tokens`, `window`,
  `trim_threshold` and `prune_target`, and every entry in `args` its
  `tokens`. If the session is still over the threshold afterwards, the
  runtime trims it itself (oldest turns first, down to `prune_target`).
  Every agent has one such hook already: the bundled extension `compaction`,
  which summarises the oldest part of the session with your own model. An
  agent without it (its attachment switched off) is on the runtime's trim
  alone; another extension's `ContextThreshold` hook may replace it.
- `CacheExpiring` — the session has sat idle for 90% of its model's prompt
  cache lifetime (`cache_lifetime` on the agent's first chat model; none set,
  never) and is above its `prune_target`: the next request will pay full
  price for the whole session, so this is the cheap moment to shrink it.
  Once per idle period, in any session (sub-agents too). `args.context`
  carries what `ContextThreshold` gets plus `depth` (0 = top level),
  `cache_lifetime`, `idle_seconds` (since the last answer came back) and that
  answer's `cache_read_tokens` / `cache_write_tokens` (null when not
  reported). Nothing follows it: no edits or a failed run leave the session
  as it was. The bundled `compaction` subscribes too: top-level sessions
  only, down to half the session's size or the prune target, whichever is
  lower.

The entry takes `event`, `handler`, `input` (below), `async` and `timeout`,
nothing else. The session waits for the script (at most `timeout` seconds,
default config `hook_timeout`) and its JSON reply may edit the session — any
turn of it, including the one still running when a `ContextThreshold` script
runs between iterations (a message arriving meanwhile waits for the script); with `"async": true` it is not waited for and its
reply is ignored. Three failures in a row (crash, timeout, refused reply)
disable the hook until the extension is promoted again (or the operator
clears `hooks.disabled`). The reply:

```json
{"edits":[{"op":"drop","call_id":"c4"},
          {"op":"replace","call_id":"c1","text":"the 5 lines that mattered"},
          {"op":"note","text":"dropped the empty search"}],
 "record":{"any":"bookkeeping of yours"}}
```

| op | fields | does |
|----|--------|------|
| `drop` | `call_id`, `turn_id`? | the call and its result leave |
| `replace` | `call_id`, `turn_id`?, `text` | a new result in the old one's place |
| `rewrite` | `entry_id`, `text` | new text for a user or assistant message, a note or a summary |
| `rewrite` | `call_id`, `turn_id`?, `args` | new arguments (an object) for a call |
| `note` | `text`, `before`? | a note before an iteration (`before`: its `entry_id`); default before the answer, or at the end while the turn runs |
| `drop_turns` | `from_turn`, `to_turn` | a run of whole turns before the newest leaves |
| `summarise` | `text`, `from_turn`, `to_turn` | a run of whole turns before the newest is replaced by your text |
| `summarise` | `text`, `from_iteration`, `to_iteration` | a run of whole iterations of the newest turn (never its answer's) is replaced by your text; the notes and summaries standing right before `from_iteration` (in `notes`, `before_iteration` = `from_iteration`) leave with it, so fold their text into yours |

A `call_id` is looked up in the newest turn unless `turn_id` names another
(providers reuse call ids across turns). `args` lists the newest turn's
iterations (`iteration_id`, `entry_id` = its first entry, `message_id` = its
assistant message, `text`, `calls`, and `reasoning` — the model's summary of
its reasoning for that response, present only when one was kept: see
`reasoning_display` on the routing entry; never the raw thinking or its
signature) with each call's `call_id`, `entry_id`,
`tool`, `args`, `protected` flag and verbatim `result.text`; `user_messages`
and `notes` (a summary among them has `"summary": true`) with their
`entry_id`; the answer as `final` (null while the turn is still running; it
carries `reasoning` the same way); and
every entry its `tokens`. By default that is all: the newest turn. To read the
conversation before it, the entry declares
`"input": {"history": 5}` (the last five turns) or `{"history": "all"}`; add
`"history_results": false` to get earlier tool results without their text,
and `"max_bytes"` (default 1048576, from 1024 to 16777216) to size the whole input
— when history does not fit, its oldest turns are left out and
`args.history_omitted` says how many. `args.history` is then oldest first:
each earlier turn in the same shape (`turn_id`, `user_messages`,
`notes`, `iterations`, `final`, `tokens`), and `{"summary":{"entry_id","text","tokens"}}`
where a summary stands between turns; `args.input` echoes what was asked for.

The runtime checks structure, never content: a call leaves only with its
result (an iteration left with no call leaves whole); a call still pending
or running cannot leave, not even with its turn; a `protected` call (one made
for its effect, `check_session`, or one that saved a secret) cannot be
dropped on its own, but may be rewritten and may leave with its whole turn or
iteration; the newest turn's answer is never edited; each entry is named by
one edit at most. Originals are never deleted — the runtime records each
edit. Text containing a secret refuses the whole reply; any refusal leaves
the session untouched. Return `"{}"` to leave it alone. The model sees a note
as `[note from extension <name>] …` and a summary as `[Summary of earlier
conversation] …`. On Anthropic, an edit inside the running turn makes the
model re-think from that point (its earlier reasoning is not replayed after
the edit); other providers keep their reasoning as it was. On every provider
the prompt cache restarts at the first changed entry, so edit in one
worthwhile pass.

## Handler contract (QuickJS)

Tool handlers are modern (ES2023-class) QuickJS scripts run in a sandboxed
engine. The handler file is evaluated as a **function body** with the call's
parsed arguments in scope as `args` — roughly `(function(args){ <file> })(args)`
— so `return` your result from the top level (a bare trailing expression
evaluates to `undefined`). Every `.qjs` file runs this way — a tool handler,
a hook, a cron script, and `js_eval` with `filename` (`args` is `{}` when none
were passed) — so a file you try with `js_eval` is promoted unchanged. A string is the result as it is; an object or array
arrives as compact JSON. An uncaught error comes back with the file's line
and column, that source line, and the calling lines if it was thrown inside a
function. If nothing is returned, buffered `console.log`
output becomes the result. A result over 64 KiB or 2000 lines comes back as
its start and its end, with a line between them naming the file in
`.tool_results/` that holds all of it, and last the
`fs.readFile(path, {lines: [a, b]})` call that reads the part left out.

A handler can be split into files: `load(path[, args])` runs another `.qjs`
file the same way — a function body with `args` in scope, your own value
rather than a copy, `{}` when absent — and returns what it returns
(`undefined` if nothing). A path starting `./` or `../` is relative to the
directory of the file that calls `load()` — so `load('./util.qjs')` in a
handler finds the file beside it in the bundle — and any other path is
relative to the workspace, as `fs` paths are; it reads only what
`fs.readFile` may. Each call runs the file again (no cache): load a shared
helper once and pass it on in `args`. One run loads at most 32 different
files, nested at most 8 deep, 1 MiB each; a file that loads itself, directly
or through others, throws. An error thrown inside a loaded file names that
file, its line and the source line.

No Node APIs, no `require`/`import` (`load()` is the way to use another file), no event loop,
no `Atomics`; use the provided host bridges. `help()` inside a script lists
them all, and `help('fs.readFile')` gives one call's options; a wrong name or
an unknown option throws an error that names the right one.

- `http_request(url[, {method, body, body_file, form, file, headers:{Name:Value}, markdownify, timeout, save_to, max_bytes, parse}])` —
  synchronous HTTP, returns `{status, content_type, headers, body}` (and
  `truncated: true` when the body passed 2 MB and was cut). `headers` is the
  final response's, after any redirect: names lower-cased
  (`r.headers['retry-after']`), a repeated header's values joined with
  `', '`, up to 16 KiB of them. On transport
  failure it returns `{status: -1, body: "", error}` instead of throwing
  (`body` is always a string) — when your host grants do not cover the URL,
  `error` names the grant to request and `denied` is `true`. A request `body`
  goes out with any method but GET and HEAD, which return an `error` instead
  of sending one (so does a HEAD with `save_to`: there is no body to save). A `User-Agent` header replaces the default `cclaw/1.0`. `markdownify: true` converts an HTML
  body to markdown for readability — it is a rendering aid, not a security
  boundary (network results are wrapped as untrusted content when sent to the
  model regardless).
  `timeout` is seconds, default 30, capped at 600 — the fetch blocks the whole
  tool child, so the cap is what stops a slow endpoint becoming a hang. Raise
  it only for calls that are legitimately slow (an LLM-backed search that
  grounds a query can take a minute from a small box), not as a blanket retry.
  `body` is text only — a binary response (image, PDF, archive) throws rather
  than hand you a corrupted string. Download those with `save_to: 'name.jpg'`:
  the bytes stream straight to that file and the call returns
  `{status, path, bytes}`. `max_bytes` caps the file (default 64 MiB); a
  non-2xx answer, a failed transfer or an over-cap body writes nothing — an
  existing file of that name is left as it was — and a non-2xx answer returns
  the error text in `body`. A symlink is written through to the file it
  points at, as `fs.writeFile` does.
  A request sends one of: `body` — a string, or a `Uint8Array` /
  `ArrayBuffer` sent as its bytes (`application/octet-stream` unless you set
  `Content-Type`); `body_file: 'path'` — the file streamed from disk with its
  exact `Content-Length` (what S3, R2 or a REST upload wants), typed by its
  first bytes for images and PDF, else `application/octet-stream`; or
  `form: {field: value}` with `file: {path, field, name, mime}` (or an array
  of them) — a `multipart/form-data` upload, where a form value is a string,
  bytes, or `{bytes, name, mime}`, `field` defaults to `'file'` and `name` to
  the file's own; leave `Content-Type` out (curl writes the boundary into
  its own). Passing two of them throws. The files of one request come to at
  most 64 MiB and never enter the script's heap. A body without a `method`
  is a POST. `{{SECRET:NAME}}` resolves in the url, the headers, a string
  `body` and form strings — never inside bytes or a file's contents.
  `parse: 'json'` returns `body` as the parsed value, built from the
  response's bytes: no string of the text is made, which is up to half the
  heap of `JSON.parse(r.body)`. Any status is parsed (an API's error is often
  JSON); an empty body is `null`; a body cut at 2 MB, or one that is not
  JSON, throws with the URL (and the status, when it is not 2xx). It cannot
  be combined with `save_to` or `markdownify`.
- `fs.readFile` / `fs.writeFile` / `fs.appendFile` / `fs.readdir` / `fs.stat` /
  `fs.lstat` / `fs.exists` / `fs.cwd` / `fs.eachLine` / `fs.find` / `fs.grep` /
  `fs.rename` / `fs.copyFile` / `fs.unlink` / `fs.mkdir` / `fs.rmdir` —
  workspace-scoped file access. `fs.readFile`
  returns a whole file of up to 2 MiB (a quarter of the heap when that is
  less) and throws for a bigger one, a directory or a FIFO. A bigger file
  reads in parts: `fs.readFile(path, {lines: [from, to]})` returns those
  lines (counted from 1, inclusive, newlines kept; at most 2000 lines and
  1 MiB; `''` past the end) without holding the rest, and
  `fs.eachLine(path, fn, {from})` calls `fn(line, n)` for every line, without
  its newline, one line in memory at a time — `fn` returning `false` stops
  it, and it returns how many lines `fn` saw (one pass; a loop of ranged
  reads rescans from the top each time). `fs.readFile(path, {parse:
  'json'})` returns the parsed value built from the file's bytes, at up to
  half the heap of `JSON.parse(fs.readFile(path))`. `fs.readFile(path,
  {bytes: true})` returns the file as a `Uint8Array` (same cap), and
  `{bytes: true, offset, length}` a slice of a file of any size (a `length`
  of up to 4 MiB, or half the heap); past the end it is empty. `encoding`
  may only be `'utf8'`: for base64 or hex read the bytes and call
  `.toBase64()` or `.toHex()`. `fs.writeFile` writes a string as
  UTF-8 and an `ArrayBuffer`, typed array or `DataView` as its bytes; any
  other object is refused (`JSON.stringify` it). It writes a temporary that
  replaces the file whole, so a write that fails or is cut off leaves the old
  file, and writes through a symlink. A failure throws (or is passed to
  the callback) naming the call, the path and why — e.g.
  `fs.readFile('x.json'): No such file or directory`, or "outside what this
  sandbox lets you read".
  `fs.find(dir, {glob, type, maxDepth, limit})` returns `{entries: [{path,
  type, size, mtime}], truncated}` for what is under `dir`, depth first, paths
  relative to it: `glob: '*.js'` matches names at any depth and
  `'src/**/*.ts'` matches paths, `type` is `'file'` or `'dir'`, `maxDepth`
  counts directories below `dir` (default 16, max 32), `limit` defaults to
  500 (max 2000) and `truncated` is true when entries were left out.
  `fs.grep(pattern, path, {glob, ignoreCase, literal, maxDepth, limit})`
  returns `{matches: [{path, line, text}], truncated}`: lines matching a JS
  regex — a string or a `RegExp` such as `/todo:\s*(\w+)/i`;
  `literal: true` matches a string as it is — in one file or in every file
  under a directory. `text` is the line without its newline, cut to 512
  bytes around the match; `limit` defaults to 200 (max 1000). Both skip
  `.git` and `node_modules`, enter a symlinked directory once (a loop is not
  followed), and follow no link out of what you may read; `fs.grep` reads a
  file of any size a line at a time (a line over 1 MiB is searched in its
  first 1 MiB) and skips binary files (named alone, one throws). A pattern
  that backtracks without end stops at the call's timeout. Neither takes a
  callback.
  To edit a file in a script, read, replace and write it:
  `s.replace(old, () => text)` keeps a `$` in `text` literal and changes only
  the first occurrence, and `s.split(old).length - 1` counts occurrences when
  it must be exactly one (the `file_edit` tool does that check for you).
  To rearrange files: `fs.rename(from, to)` moves a file or directory
  (across filesystems it throws: copy, then unlink); `fs.copyFile(from, to)`
  copies up to 64 MiB without reading it into your script and replaces `to`
  whole; `fs.appendFile(path, data)` adds a string or bytes to the end,
  creating the file; `fs.unlink(path)` deletes a file (a directory throws);
  `fs.mkdir(path, {recursive: true})` makes the directories on the way too;
  `fs.rmdir(path)` removes an empty directory — there is no recursive
  delete. `fs.exists(path)` is `true` or `false` (false too for a path you
  may not read). Every path one of these writes must be one you may write.
  `fs.readdir` lists at most 5000 entries and throws for a bigger directory
  (`fs.find` with a glob and a limit lists part of it). Each of these has a
  `…Sync` name too; none takes a callback.
- `LLM(prompt[, {system, purpose, model, max_tokens, temperature, timeout, images, extra, full}])` — a
  completion from your own model routing list, returned as a string
  (`full: true` returns `{text, model, id, status, body}`; `extra` is merged
  into the provider request body, e.g. `{tools: [{google_search: {}}]}`). Only
  what your handler returns enters your context, so you can map it over data
  or chain calls without spending context on the intermediate results.
  `purpose: 'utility'` uses your utility list — the cheaper models your
  operator set aside for side work — and falls back to your chat list when
  you have none; the only other value is `'chat'`, the default.
  `images: ['photo.jpg']` attaches image files (JPEG, PNG, GIF, WebP) for the
  model to look at — this is how you see a picture you downloaded. Pick a
  model that can see with `model`.
- Bytes and text: `new TextEncoder().encode(str)` is a string's UTF-8 as a
  `Uint8Array` (a lone surrogate becomes U+FFFD), and `new
  TextDecoder().decode(bytes)` the reverse — UTF-8 only, a leading BOM
  dropped unless `{ignoreBOM: true}`, an invalid sequence as U+FFFD or, with
  `{fatal: true}`, a throw naming its offset; no streaming. Base64 and hex are
  the standard `Uint8Array` methods: `u8.toBase64({alphabet: 'base64url',
  omitPadding: true})`, `Uint8Array.fromBase64(s)`, `u8.toHex()`,
  `Uint8Array.fromHex(s)`. `btoa`/`atob` are there for Latin-1 strings
  (`btoa(user + ':' + pass)` for Basic auth); they refuse bytes and
  characters past U+00FF, naming the call that works. There is no `Buffer`
  and no `FormData` (`form` and `file` on `http_request` are that).
- `crypto` — hashing and signing, synchronous: `crypto.hash(alg, data,
  enc)` with `alg` `'sha256'`, `'blake2b'` or `'blake2b-256'` over a string
  (its UTF-8) or bytes; `crypto.hashFile(alg, path, enc)` the same for a file
  of any size, streamed from disk (an upload's `x-amz-content-sha256`);
  `crypto.hmac('sha256', key, data, enc)`; `enc` is `'hex'` (the default),
  `'base64'`, `'base64url'` (unpadded, for JWT) or `'bytes'` for a
  `Uint8Array` you can chain into the next HMAC (an AWS SigV4 signing key).
  `crypto.timingSafeEqual(a, b)` compares signatures in constant time;
  `crypto.randomBytes(n)` (up to 65536), `crypto.getRandomValues(typedArray)`
  and `crypto.randomUUID()` draw from the system's CSPRNG. There is no SHA-1
  or MD5, no `createHash` and no `crypto.subtle`. `crypto` never resolves a
  `{{SECRET:NAME}}`: a placeholder is hashed as its text. To sign with a
  secret, pass the placeholder in the call's `args` (or `code`), where it is
  filled in before the script runs.
- `HTML.toMarkdown(str)` — convert an HTML page to markdown (scripts and
  styles dropped, headings, lists and links kept). The converter `web_fetch`
  uses; `web_fetch` itself is a shipped extension built on these globals
  (`extensions/web-fetch/fetch.qjs` in the cclaw source).
- `XML.parse(str)` (alias `xml.parse`) — parse XML/RSS/Atom/sitemaps into a
  plain object, the JSON.parse of XML. Reach for it instead of regex.

  ```js
  var d = XML.parse(http_request(feedUrl).body);
  var items = d.rss.channel.item;              // array when repeated, object when single
  return items.map(function (it) { return it.title + ' — ' + it.link; }).join('\n');
  ```

  The shape follows the fast-xml-parser convention: element names become keys,
  attributes become `@_name` keys, a text-only element collapses to a plain
  string, and an element with both text and children keeps its text under
  `#text`. **A repeated element is an array but a single one is not** — write
  `[].concat(d.rss.channel.item)` when a feed might carry only one entry.

  Entity handling is deliberately forgiving, because real feeds are not
  well-formed: the five XML built-ins and numeric references decode, the common
  HTML names (`&nbsp;` `&mdash;` `&rsquo;` …) decode, and anything else —
  including a bare `&` in `AT&T` — survives as literal text rather than failing
  the document. Inside CDATA and comments nothing is rewritten.

  Nodes have **no prototype**, so an element named `constructor` or `toString`
  is data like any other; use `Object.keys(node)` rather than
  `node.hasOwnProperty(...)`.

  Three more things worth knowing before you match on a value. **Values are
  always strings** — `<count>3</count>` gives `"3"`, not `3` (fast-xml-parser
  would coerce it; we do not), so compare with `Number(x)` or `===  "3"`.
  **Namespace prefixes are kept verbatim and never resolved**, so `xmlns`
  declarations are ignored and you match `d.rss.channel['media:content']` by
  the literal prefix the feed used — which is what feed vocabularies
  (`media:`, `dc:`, `content:`) expect anyway. And a **repeated attribute
  keeps the last occurrence** (`<r a="1" a="2"/>` → `@_a: "2"`), silently;
  that input is malformed XML, and this matches fast-xml-parser.

  Failures throw: a `SyntaxError` naming the defect ("close tag does not match
  the open tag", "document ended mid-element (truncated?)") or an
  `InternalError: out of memory` when the document is too big for the heap.
  The tree costs roughly **3× the document**, so the 8MB default heap
  (`js_heap_mb`) takes documents up to ~3MB; nesting is capped at 128 levels.
  Past that, fetch a narrower feed — the OOM message quotes the live limit.
- `sleep(ms)` — wait that many milliseconds (between polls, after a 429).
  It throws at once, without waiting, when `ms` is more than the time left
  before the call's timeout.
- `getConfig(key)` — this extension's own `config[]` value (registry key
  `<name>.<key>`), string or `null`, read-only. The twin of `channel.getConfig`
  on the channel surface. Values are resolved before the sandbox is entered;
  secret keys are excluded — put `{{SECRET:NAME}}` in the config value and it
  arrives interpolated.
- `sqlite(path, {readonly})` — a SQLite database file in the workspace (made
  if missing), or `':memory:'`. `db.query(sql, params, {limit})` returns rows
  as objects (1000 by default, at most 5000; past that, add a LIMIT or
  aggregate in SQL), `db.exec(sql, params)` writes and returns `{changes,
  lastInsertRowid}`, `db.transaction(fn)` wraps a run of writes, `db.close()`.
  Params are an array for `?` or an object for `:name`. FTS5 and the JSON
  functions are there, and `readfile(path)` in SQL reads a file:
  `SELECT value FROM json_each(readfile('data.json'))`. A database is kept to
  its one file: no ATTACH, VACUUM or extensions, and a file grows to at most
  64 MiB. Opening a database in WAL mode converts it to rollback mode on disk
  (its `-wal` is removed, its rows kept). Use it for state an extension keeps between calls, or
  for data too big for the heap.

Keep handlers small and side-effect free where possible — network egress
still goes through the egress proxy and your host grants.

## Skills

A skill is a directory with a `SKILL.md` whose frontmatter has `name:` and
`description:`. Only the index (name + description) enters your context;
read the full SKILL.md with `file_read` when the task matches. Personal skills
in `agents/<you>/skills/` shadow extension skills of the same name.

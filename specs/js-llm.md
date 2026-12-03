# LLM() — completions from sandboxed JavaScript

The `LLM()` global lets code in the js child (js_eval, extension tools, cron scripts)
run completions against the agent's **own** model routing list. It is a plain
function, and that is the point: compose it — map it over data, use it as a
classifier, chain models — and only what your code *returns* enters the
agent's context; intermediate calls burn provider tokens but not context.
`web_search` (extensions/gemini-search) is the reference example: grounded
search in ~20 lines, no endpoint URL, no key, no `{{SECRET}}`.

LLM is a callable
namespace (all-caps, like `XML`): future shapes — `LLM.embed`,
`LLM.transcribe`, `LLM.batch` — hang off the same global as the core grows
them.

## API

```js
LLM(prompt)                       // -> completion text (string)
LLM({messages:[{role,content}]})  // conversation form
LLM(prompt, {
  system: "...",                  // prepended system message
  purpose: "utility",             // which routing list: "chat" (default) or "utility"
  model: "gemini",                // substring-match within that list
  max_tokens: 1024, temperature: 0,
  timeout: 90,                    // secs per attempt (default 120, max 600)
  images: ["photo.jpg"],          // files the model should look at
  extra: {...},                   // merged into the provider body last
  full: true                      // -> {text, model, id, status, body}
})
```

Any other key in `opts` throws a `TypeError` naming the accepted ones (the
prelude checks it against `API_SPEC`, `templates/js_prelude.js`).

### Purpose

An agent has one routing list per purpose ([providers.md](providers.md)).
`opts.purpose` says which one the call walks:

- `"chat"` — the default: the models that drive the agent's turns.
- `"utility"` — the agent's `utility` list, meant for cheap side work
  (classifying, summarising, a post-turn review). An agent that has no
  utility list is served from its chat list, so a script can always ask for
  `utility` and name no model. A utility list that exists but has nothing
  routable on it (every entry disabled or keyless) is an error, not a quiet
  move to the chat models.

Anything else — the media purposes `image` and `audio`, an unknown word, a
non-string — throws `LLM: opts.purpose must be "chat" or "utility"` and sends
nothing. The media lists pick the model that transcribes inbound media for
the runtime; a script that wants a model to look at a picture uses
`opts.images` with `opts.model`. `opts.model` narrows within the chosen list
and never reaches across lists.

### Images

`opts.images` is a list of file paths (JPEG, PNG, GIF, WebP). They are
attached to the last user message. Use `opts.model` to pick a model that can
see: a model that cannot returns an empty completion, which counts as a
failure, so the walk moves on to the next model in the routing list.

```js
http_request(url, {save_to: "post.jpg"});          // binary goes to a file
LLM("What does this show?", {images: ["post.jpg"], model: "gemini"});
```

The file is read and base64-encoded by the C stub in the tool child, in the
child's own sandboxed view of the filesystem, and spliced into the request
text. It is never a JS value, so the engine's heap limit does not bound it.
The type comes from the file's first bytes, not its name. The parent checks
the type and the encoding again (the child is sandboxed code), then builds
the provider's form: content parts with a `data:` URL for the OpenAI format, image blocks for Anthropic,
`inlineData` parts for Gemini. Total image bytes per call are capped at
`LLM_IMAGES_MAX` (15 MB), which follows the roughly 20 MB of inline data
providers accept. The copy of the request kept in `llm_responses` has the
image bytes replaced by their length.

A script may also pass OpenAI content parts itself
(`content: [{type:"text",...},{type:"image_url",image_url:{url:"data:..."}}]`).
They pass through unchanged to an OpenAI-format provider and are translated
for Gemini. An `http(s)` image URL is not fetched for Gemini; the model is
told the image was not sent.

Throws on total failure with a per-candidate trail (`"m1: http 503 …; m2:
timed out"`); immediately when `opts.model` matches nothing — LLM() can only
use models already routed to the agent; and when the per-call cap is hit
(config `llm_max_calls_per_tool`, default 25, 0 = unlimited).

## How it works

The child holds **no key, no URL, no routing knowledge** — `qjs_llm.c` is a
marshaling stub. It ships `{messages, opts}` (length-prefixed JSON, one
request per connection) over a per-call UDS the dispatching parent serves
(`llm_bridge.c`, `<agent-dir>/.llm.<pid>.<seq>.sock`, bind-mounted into the
sandbox as `$CCLAW_LLM_SOCK`). The parent (`llm_request`, llm_proc.c) does
everything:

- **Routing**: the agent's `agent_models → models → providers` join — the
  same loader and order that serves the agent's own turns, over the list
  `opts.purpose` names. Walks the ladder
  on failure; actively-degraded models are sidelined but the walk is never
  emptied; success/failure feeds the same health counters as turn traffic.
- **Body in SQL**: one prepared statement per wire format (OpenAI chat /
  native Gemini `generateContent` / Anthropic Messages, which takes no
  `temperature` and defaults `max_tokens` to 16000), llm_payload.c style. Merge order:
  cclaw-built fields ← provider `request_extra` + effort fragment ← caller
  `opts.extra` ← the model and provider `request_extra` once more. So
  `opts.extra` adds fields and may change the route's effort, but cannot
  name another model or undo an operator's provider setting (such as
  OpenRouter's zero-retention flag). RFC-7386 `json_patch` null-removal is
  what makes optional fields disappear.
- **Accounting**: gated by `token_rate_limit`; every attempt archived to
  `llm_responses` stamped with the calling session/iteration and a source
  label (`jsllm_ok js:web_search`, `jsllm_http_429 cron:digest`) — `cclaw
  resp` shows them like any other row.
- **Keys**: resolved at call time (env or `scope='system'` secrets, same
  rule as turn routing), used for one request, wiped. They exist only in the
  parent process.

A bridge that cannot start is logged with its reason (`llm_bridge: not
started for <source> — …`) and the script's `LLM()` throws `not available in
this context`. The one cause a deployment can produce: the socket lives in
the agent directory and a socket address holds 107 bytes, so an agent
directory deeper than about 85 characters leaves that agent's scripts without
`LLM()`. The egress proxy's socket sits in the same directory under the same
limit.

The per-call socket is the identity: the parent knows which tool call (and
therefore which session/agent) each connection belongs to without the
sandboxed child asserting anything.

## Trust boundaries

- **Authority is the routing lists.** No separate grant: a script can spend
  what is on the agent's chat list and its utility list, both written by the
  operator. `opts.model` narrows within a list and can never widen it, and
  `opts.extra` cannot either: a `model` in it is overwritten.
- **Children never see keys.** Not "held C-side" — absent from the process.
- **No egress widening.** The child's allowlist is untouched; completions
  never leave the parent. Network `none` (the `offline` sandbox) gets no
  bridge socket at all — no packets on the child's behalf, whoever sends
  them.
- **Spend is metered**: `llm_max_calls_per_tool` per call,
  `token_rate_limit` globally, the tool timeout as the outer wall-clock
  bound.

## Non-goals

- No streaming, no tool-calling loop inside LLM() — one request, one text.
  A tool needing an agentic loop should be a sub-agent, not a JS loop.
- No per-extension model config: model choice is `opts.purpose` and
  `opts.model` against the agent's routing, so the operator's `agent_models`
  stays the single source of truth.
- No concurrent calls — `LLM()` blocks inside the native function, so
  `Promise.all` over it is legal and correct but executes serially.
  Deliberate: no promise lifetimes held C-side, no interleavings to get
  wrong; the failure mode is slowness against the (caller-raisable) tool
  timeout, never a wrong answer. Revisit only when a real extension needs
  fan-out (mapping `LLM()`/`http_request` over a list, where serial
  wall-clock = N × latency — e.g. grounded Gemini calls run ~48s each).
  The known design when that day comes is a two-layer promise bridge
  (seen in `reference/pi_agent_rust`): the native side returns an opaque
  call_id immediately and a small JS shim owns the pending-promise map, so
  completions arrive as plain data over the existing per-call socket and
  all promise lifetime management stays in JS where GC handles it — C
  never holds a JSValue across an await.

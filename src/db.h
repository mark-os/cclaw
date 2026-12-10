#ifndef CCLAW_DB_H
#define CCLAW_DB_H

/* The cclaw.db data layer — sessions, entries, tool_calls, agents, and the
 * rest of the durable state. State has one home (AGENTS.md); this is the
 * API to it. Owns schema init + forward patching and the row-level helpers.
 */

#include "sqlite3.h"
#include "types.h"
#include <sys/types.h>

/* Install the process-global SQLite error log handler. Must be called once,
 * before the first db_open() (i.e. before sqlite3_initialize runs). */
void db_configure_logging(void);

/* Open DB at path, set WAL mode + pragmas, create tables.
 * Returns NULL on failure. */
sqlite3 *db_open(const char *path);

/* Handle identity for the change log (specs/operations.md). db_open registers
 * cclaw_actor()/cclaw_context() on every handle with actor "unknown"; the
 * opener names itself ("daemon", "cli", "dashboard", "llm_worker", ...).
 * db_set_context labels what the handle is doing right now ("approval:41");
 * NULL clears it. db_identity_register is for a handle db_open did not make
 * (the `cclaw sqlite3` verb's). */
int db_identity_register(sqlite3 *db, const char *actor);
void db_set_actor(sqlite3 *db, const char *actor);
void db_set_context(sqlite3 *db, const char *context);
void db_get_context(sqlite3 *db, char *out, size_t out_sz);   /* "" when none */

/* Open a database *file* to look at, not to use: read-only and immutable, so
 * SQLite creates no -wal/-shm beside it. For snapshots and kept copies that
 * must stay exactly the bytes they are (a snapshot about to be renamed into
 * place must not acquire sidecars). NULL if it cannot be opened. */
sqlite3 *db_open_immutable(const char *path);

/* Apply schema (CREATE TABLE IF NOT EXISTS). Call once from main process. */
int db_ensure_schema(sqlite3 *db);

/* 1 if the DB's schema generation is compatible with this build (fresh/empty,
 * current, or successfully patched forward), 0 if this build can't use it.
 * Check before db_ensure_schema — a stale DB silently misbehaves
 * otherwise. Applies pending schema patches as a side effect. */
int db_schema_compat(sqlite3 *db);

/* Read-only schema inspection — reports where a DB stands relative to this
 * build without applying patches (unlike db_schema_compat). For --doctor. */
typedef enum {
    DB_SCHEMA_FRESH,      /* empty — initialized at the current version on first run */
    DB_SCHEMA_CURRENT,    /* stamped with this build's version */
    DB_SCHEMA_UPGRADABLE, /* older, in patch range — auto-upgraded at next startup */
    DB_SCHEMA_FUTURE,     /* stamped by a newer build — refused */
    DB_SCHEMA_TOO_OLD     /* below CCLAW_SCHEMA_MIN — refused; hop through v0.8.0 */
} DbSchemaState;
DbSchemaState db_schema_state(sqlite3 *db, int *user_version);

/* Seed default config + provider. Call once from main() on first run. */
int db_seed_defaults(sqlite3 *db);

/* Set mmap + reduced cache pragmas for child processes (short-lived). */
void db_set_child_pragmas(sqlite3 *db);

/* Enable sqlite3_trace_v2 profiling (slow queries → WARN, all → TRACE). */
void db_enable_trace(sqlite3 *db);

/* Slow-query WARN threshold in ms (config key sql_slow_ms, default 100).
 * 0 disables the warning; statements still show at TRACE. */
void db_set_slow_query_ms(int ms);

/* Close DB handle. */
void db_close(sqlite3 *db);

/* Session CRUD */

/* Create session, returns id (>0) or -1 on error. agent_name may be NULL.
 * parent_session_id = -1 for top-level sessions. depth = 0 for top-level. */
int64_t session_create(sqlite3 *db, const char *name, const char *agent_name,
                       int64_t parent_session_id, int depth);

/* As session_create, but freezes a per-session tool scope. tool_filter is a
 * JSON array of tool names (NULL = unrestricted); anything else fails the
 * insert. Effective tools = grants ∩ filter — the filter never grants. */
int64_t session_create_filtered(sqlite3 *db, const char *name, const char *agent_name,
                                int64_t parent_session_id, int depth,
                                const char *tool_filter);

/* 1 if session's tool_filter is NULL or contains tool_name; 0 otherwise
 * (including unknown session — fail closed). */
int session_tool_allowed(sqlite3 *db, int64_t session_id, const char *tool_name);

/* 1 unless the chat pinned to this session has a tool_filter without
 * tool_name. A session no chat pins answers 1. Read live: an edit to the
 * chat's filter applies to the next call. */
int chat_tool_allowed(sqlite3 *db, int64_t session_id, const char *tool_name);

/* sessions.tool_filter ∩ the pinned chat's tool_filter into *out, as a JSON
 * array (heap); NULL when neither has one, which means unrestricted. -1 with
 * *out NULL when the session's row could not be read: a caller that grants
 * on the answer (a sub-agent's scope) must not take that NULL for "no
 * filter". The callers that only describe the tools to the model may. */
int session_effective_tool_filter(sqlite3 *db, int64_t session_id, char **out);

/* Get branch from leaf→root for session. Returns entries in root→leaf order.
 * Caller must free returned array and entry string fields. Sets *count.
 * Test-only: the standard read-back assertion helper across the suite —
 * production reads branches via inline SQL (llm_payload.c, context.c). */
Entry *session_get_branch(sqlite3 *db, int64_t session_id, int *count);

/* Appended by get_response_text() when the message it delivers was cut short by
 * the model's output cap (STOP_REASON_LENGTH) — without it a truncated answer
 * is indistinguishable from one that simply ended. Render-path only: the stored
 * entry keeps the model's bytes, so the context window never sees this. */
#define RESPONSE_TRUNCATED_NOTICE \
    "\n\n[truncated: response hit the model's max output length]"

/* Resolve deliverable response text from session branch.
 * Returns last non-empty assistant content, or NULL if none.
 * Caller frees returned string. */
char *get_response_text(sqlite3 *db, int64_t session_id);

/* Get agent_name for session. Returns heap-allocated string or NULL. */
char *session_get_agent_name(sqlite3 *db, int64_t session_id);

/* Get depth for session. Returns depth (0 = top-level) or 0 on error. */
int session_get_depth(sqlite3 *db, int64_t session_id);

/* Set leaf_id for session. Returns 0 on success, -1 on error. */

/* Append entry as child of current leaf, update session leaf_id.
 * If session has no entries (leaf_id == -1), entry becomes root (parent_id = -1).
 * Returns new entry id (>0) or -1 on error. */

/* Append entry as child of a specific parent (for branching).
 * Updates session leaf_id to new entry. Returns new entry id or -1. */

/* Free an Entry array returned by session_get_branch. */
void entry_branch_free(Entry *entries, int count);

/* Set the 32-byte encryption key for secrets-table operations.
 * Must be called before any db_secret_* read/write. */
void db_set_secret_key(const uint8_t key[32]);

/* Wipe the master key from this process's memory. Used in the forked tool-exec
 * broker so the relay process carries no key material. */
void db_wipe_secret_key(void);

/* Returns 1 if the master secret key is loaded in this process, 0 otherwise. */
int db_secret_key_loaded(void);

/* "In flight" (SQL over a sessions row aliased s) = non-idle OR idle with
 * an unconsumed inbox row. The inbox arm is what makes the cap batch-aware: a
 * just-launched child is idle with its spawn task queued until the event loop
 * gets around to it, and every launch in one assistant batch dispatches
 * before that happens — counting state alone, a single 30-launch batch would
 * sail past the cap the same calls spread over iterations are refused by.
 * A finished child (idle, drained inbox) frees its slot either way. Shared by
 * the session_max_active launch gate and cron's one-live-fire interlock. */
#define SESSION_IN_FLIGHT \
    "(s.state != 'idle' OR EXISTS(SELECT 1 FROM inbox i" \
    "  WHERE i.session_id = s.id AND i.consumed = 0))"

/* System-wide in-flight sub-agent sessions (non-idle or spawn still queued)
 * — the session_max_active launch gate's counter. */
int session_count_active_agents(sqlite3 *db);

/* Sessions holding a resource (in-flight llm_job or running tool child,
 * blocking launch_agent excluded), minus exclude_session_id. The counting
 * rule of the session_max_concurrent drain gate — see the definition for why
 * "non-idle" would deadlock. */
int session_count_resource_holders(sqlite3 *db, int64_t exclude_session_id);

/* Get next iteration_id for a session (MAX(iteration_id)+1, or 1 if none). */
int64_t db_next_iteration_id(sqlite3 *db, int64_t session_id);

/* Append entry with explicit iteration_id. Like entry_append but tags the entry. */
int64_t entry_append_with_iteration(sqlite3 *db, int64_t session_id, const Message *msg, int64_t iteration_id);

/* Append a flat typed entry. type is one of: "system", "user_message",
 * "assistant_message", "reasoning", "tool_call", "tool_result".
 * content: text payload. tool_call_id/tool_name used for tool_call/tool_result.
 * Returns new entry id or -1. */
int64_t entry_append_typed(sqlite3 *db, int64_t session_id, int64_t iteration_id,
                           const char *type, int part_index, const char *content,
                           const char *tool_call_id, const char *tool_name,
                           int is_error, StopReason stop_reason,
                           const char *model, int usage_in, int usage_out,
                           int64_t cost_nano);

/* Append one scheduled-script result (type='cron_result', role=assistant, no
 * iteration). data carries {source:'cron', job:<name>} — the provenance the
 * fire-outcome streak reads and the payload serializer labels the entry with.
 * Only legal at a turn boundary (the mid-turn invariant); a mid-turn script
 * completion queues an inbox row instead. Returns the entry id or -1. */
int64_t entry_append_cron_result(sqlite3 *db, int64_t session_id,
                                 const char *job_name, const char *content,
                                 int is_error);

/* ── Process registry + per-session liveness ──────────────────────
 * A registry row is considered dead once its pid is gone or it has missed a
 * heartbeat for longer than PROCESS_TTL_SEC. The heartbeat fires from the
 * periodic loop well inside this window. */
#define PROCESS_TTL_SEC 60

/* This process's instance id (stamped into sessions.owner_instance by the
 * session_set_state CAS). Set once after process_register; "" until then. */
void db_set_instance_id(const char *id);

/* Insert a registry row with a fresh random instance id (lower-hex of 16
 * random bytes). Writes the id into out_id. Returns 0 on success, -1 on error. */
int process_register(sqlite3 *db, const char *mode, int pid, char *out_id, size_t out_sz);

/* Refresh this process's heartbeat_at. Returns 0 on success. */
int process_heartbeat(sqlite3 *db, const char *id);

/* Remove this process's registry row (clean shutdown). Returns 0 on success. */
int process_unregister(sqlite3 *db, const char *id);

/* Prune dead registry rows (missed heartbeat > ttl_sec, or pid gone). Returns 0. */
int process_gc_dead(sqlite3 *db, int ttl_sec);

/* 1 if the given instance id has a fresh, pid-present registry row, else 0. */
int process_is_live(sqlite3 *db, const char *id, int ttl_sec);

/* Set session state (idle, running, waiting, error). Returns 0 on success. */
int session_set_state(sqlite3 *db, int64_t session_id, const char *state);

/* Hold the session for an awaited hook of `event`: state 'settling' and
 * sessions.settle_event in one guarded write (from idle or tool_running
 * only). Every other transition clears settle_event. 0 on success. */
int session_set_settling(sqlite3 *db, int64_t session_id, const char *event);

/* Turn iteration tracking */
int session_set_iteration(sqlite3 *db, int64_t session_id, int iter);
int session_bump_iteration(sqlite3 *db, int64_t session_id);

/* The per-turn materialized user context block. Written once at turn start
 * (NULL/empty clears), read back verbatim by tool-loop iterations so the
 * request prefix stays byte-stable across the turn (prompt caching). */
int session_set_turn_context(sqlite3 *db, int64_t session_id, const char *text);
char *session_get_turn_context(sqlite3 *db, int64_t session_id);  /* caller frees */

/* Set parent_tool_call_id on a child session (blocking sub-agent) */
int session_set_parent_tool_call_id(sqlite3 *db, int64_t session_id, const char *call_id);

/* ── Delivery edges (specs/delivery.md) ───────────────────────────
 * A session's outbound edges live in delivery_edges; advance.c evaluates them
 * at turn boundaries. These are the shared primitives. */

/* 1 iff the whole subtree rooted at session_id is settled: every session
 * idle, no unconsumed inbox rows, no llm_jobs, no pending/running tool_calls.
 * The unconsumed-inbox condition is load-bearing: after a grandchild finishes,
 * everyone is momentarily idle while its result sits in the middle session's
 * inbox — that state is not quiescent. Derived, never stored. 0 on query
 * error (fail-closed toward holding delivery; the sweep retries). */
int session_subtree_quiescent(sqlite3 *db, int64_t session_id);

/* 1 iff p is one of the five policies: iteration|digest|turn|quiescent|explicit. */
int delivery_policy_valid(const char *p);

/* The policy an edge row `e` delivers under, as an SQL expression over a
 * delivery_edges row aliased `e`. A channel edge has none of its own: it is
 * the delivery_mode of the chat the session belongs to, read now ('auto' =
 * turn; an unknown value or a missing chat row = turn). A person is on the
 * other end of a chat: each turn's answer is posted when the turn ends, where
 * 'quiescent' — the default between agents — would hold "I've started it"
 * until the sub-agents settle. Every other edge carries its frozen policy.
 * The one definition every reader uses. */
#define EDGE_POLICY \
    "(CASE WHEN e.target_kind <> 'channel' THEN e.policy ELSE COALESCE(" \
    "  (SELECT CASE WHEN c.delivery_mode IN" \
    "                 ('iteration','digest','turn','quiescent','explicit')" \
    "               THEN c.delivery_mode ELSE 'turn' END" \
    "     FROM sessions es JOIN channel_chats c" \
    "       ON c.channel_name = es.channel_name AND c.chat_id = es.chat_id" \
    "    WHERE es.id = e.session_id), 'turn') END)"

/* The policy a new child's standing parent edge inherits: the launcher's own
 * outbound (non-one-shot) edge policy, frozen at launch — tool_filter
 * precedent. 'explicit' does not inherit and roots have no edge; both fall
 * back to the registry default agent_delivery_default. Returns heap, never
 * NULL, always a valid policy. */
char *delivery_policy_resolve(sqlite3 *db, int64_t launcher_session_id);

/* Insert an edge row (INSERT OR IGNORE — idempotent on the per-session
 * (kind, ref) key). A channel edge takes policy NULL (its chat holds it);
 * every other kind needs a valid policy. Returns 0 on success (including
 * already-present), -1 on error or invalid policy. */
int delivery_edge_create(sqlite3 *db, int64_t session_id, const char *kind,
                         const char *ref, const char *policy, int one_shot);

/* The channel edge of a session just bound to a chat (sessions.channel_name
 * already stamped), cursor at the session's leaf — 0 when it has no entries:
 * nothing already said is posted, everything said after is owed, and the
 * sweep can find a reply whose delivery a crash cut off. Call it in the
 * transaction that binds. An existing edge (and its cursor) wins. 0 on
 * success, including a session with no channel; -1 on error. */
int delivery_edge_bind_channel(sqlite3 *db, int64_t session_id);

/* Overwrite the policy of a session's non-one-shot edge of the given kind
 * (launch_agent's explicit `delivery` override). Returns 0 on success. */
int delivery_edge_set_policy(sqlite3 *db, int64_t session_id, const char *kind,
                             const char *policy);

/* Inbox primitives */
typedef struct {
    int64_t id;
    int64_t session_id;
    char *source;
    char *source_ref;
    char *payload;
    int64_t created_at;
} InboxItem;

/* Insert a message into the inbox. Returns row id (>0) or -1 on error.
 * source_ref (NULL-able) is provenance whose meaning belongs to source —
 * 'cron' → job name, 'agent_result' → child session id — and the drain
 * turns it into a [tag] on the entry content. */
/* The default agent (config default_agent, else the oldest agent; caller
 * frees; NULL when there is none) and an agent's most recently updated
 * session (0 when none) — where a note for the operator goes. */
char *db_default_agent_name(sqlite3 *db);
int64_t db_recent_session(sqlite3 *db, const char *agent);

int64_t inbox_insert(sqlite3 *db, int64_t session_id, const char *source,
                     const char *source_ref, const char *payload);

/* Scan payload for secrets, redact findings, then insert. */
int64_t inbox_insert_scanned(sqlite3 *db, int64_t session_id, const char *source,
                             const char *source_ref, const char *payload);

/* Peek at unconsumed inbox items for a session (oldest first, max `limit`).
 * Test-only (with inbox_count): non-destructive inbox assertions — production
 * drains via inbox_consume_into_entries. */
InboxItem *inbox_peek(sqlite3 *db, int64_t session_id, int limit, int *count);

/* Free an InboxItem array returned by inbox_peek. */
void inbox_items_free(InboxItem *items, int count);

/* Count unconsumed inbox items for a session. Returns count or -1 on error. */
int inbox_count(sqlite3 *db, int64_t session_id);

/* Consume unconsumed inbox items into session entries (no transaction).
 * Caller must hold an open transaction. Returns count (≥0) or -1 on error. */
int inbox_consume_into_entries_locked(sqlite3 *db, int64_t session_id, int limit);

/* Atomically consume unconsumed inbox items into session entries.
 * Returns number of items consumed (≥0) or -1 on error (transaction rolled back). */
int inbox_consume_into_entries(sqlite3 *db, int64_t session_id, int limit);

/* agents table — DB-authoritative agent identity */
typedef struct {
    char *name;
    char *system_prompt;
    char *description;
    int64_t created_at;
} AgentRow;

/* Get agent row by name. Returns NULL if not found. Caller frees with agent_row_free. */
AgentRow *db_agent_get(sqlite3 *db, const char *name);

/* List all agent names from cclaw.db agents table.
 * Returns heap-allocated array of names (each heap-allocated). Sets *count.
 * Caller must free each name and the array. */
char **db_agent_list(sqlite3 *db, int *count);

/* Insert or update agent row. Returns 0 on success, -1 on error. */
int db_agent_upsert(sqlite3 *db, const char *name, const char *description,
                    const char *system_prompt);

/* Sensitivity axis (specs/trust.md): operator-owned host labels, global.
 * db_sensitive_hosts returns the kind='host' values as a heap array of heap
 * strings (NULL if none). Caller frees each entry and the array. add/rm
 * return 0 on success, -1 on error (rm: 0 even if absent). */
char **db_sensitive_hosts(sqlite3 *db, int *count);
int db_sensitive_host_add(sqlite3 *db, const char *host);
int db_sensitive_host_rm(sqlite3 *db, const char *host);

/* Manifest-declared egress for one tool (specs/trust.md, Q1). Returns the
 * hosts a *promoted* extension tool declared in its manifest (heap array of
 * heap strings, NULL if none; caller frees each entry and the array). A
 * non-NULL result REPLACES the agent's host grants for calls of that tool.
 * NULL means "runs under the agent's grants" and is the answer for every
 * builtin (ingested with extension_name NULL) and every draft (never
 * ingested) — which is how promotion, and only promotion, activates a
 * declaration. */
char **db_tool_declared_hosts(sqlite3 *db, const char *tool_name, int *count);

/* Secret-to-host bindings (specs/trust.md fail-closed credential rule).
 * db_secret_hosts returns the hosts bound to one secret name (heap array of
 * heap strings, NULL if none; caller frees). bind/unbind return 0/-1. */
char **db_secret_hosts(sqlite3 *db, const char *secret_name, int *count);
int db_secret_host_bind(sqlite3 *db, const char *secret_name, const char *host);
int db_secret_host_unbind(sqlite3 *db, const char *secret_name, const char *host);

/* Secret store (specs/security.md): DB-backed secrets, encrypted at rest with
 * the process-wide master key (db_set_secret_key). All fail -1 if the key
 * isn't loaded (db_secret_key_loaded() == 0).
 * db_secret_set: insert or replace name -> value (source/scope as given;
 * NULL scope = 'agent'). scope='system' rows are daemon-consumed provider
 * keys — excluded from db_secrets_load and thus from interpolation.
 * db_secret_rm: delete the name everywhere — its secrets row, its
 * secret_hosts bindings and every 'secret' grant naming it — in one
 * transaction (0 even if absent). removed (may be NULL) gets the three row
 * counts in that order.
 * db_secret_capture: an agent's own new secret (save_secret, secret_create):
 * store it and grant it to that agent (source 'capture') atomically.
 * db_secret_exists: 1 if a row with this name exists, 0 otherwise/on error.
 * db_secrets_load: decrypt every scope='agent' row into a heap ShellSecret
 * array (caller frees with shell_secrets_free); *count=0/NULL if none or key
 * not loaded.
 * db_secret_get_system: decrypted value of one scope='system' secret. */
int db_secret_set(sqlite3 *db, const char *name, const char *value,
                  const char *source, const char *scope);
int db_secret_rm(sqlite3 *db, const char *name, int removed[3]);
int db_secret_capture(sqlite3 *db, const char *name, const char *value,
                      const char *source, const char *agent);
int db_secret_exists(sqlite3 *db, const char *name);
ShellSecret *db_secrets_load(sqlite3 *db, size_t *count);
char *db_secret_get_system(sqlite3 *db, const char *name);

/* Seed agent from disk if not in DB. Loads agent.json + system.md from agents_dir.
 * Returns agent row (from DB after potential seed). Caller frees with agent_row_free. */
AgentRow *db_agent_seed(sqlite3 *db, const char *agents_dir, const char *name);

/* Free AgentRow. */
void agent_row_free(AgentRow *row);

/* Atomic agent rename: cascades to all tables. Returns:
 * 0=success, -1=busy (sessions active), -2=name conflict, -3=invalid name, -4=not found */
int agent_rename(sqlite3 *db, const char *old_name, const char *new_name,
                 int64_t requesting_session_id);

/* Quiesce lease on an agent (agents.hold_until/hold_holder): while held, no
 * new turn opens for that agent (advance_session). Acquire returns 0, or -1
 * when another holder's lease is still live (or the agent is missing).
 * Refresh/release are holder-scoped no-ops for anyone else. holder is a free
 * string identifying the taker ("cli:<pid>"). */
int agent_hold_acquire(sqlite3 *db, const char *name, int seconds, const char *holder);
int agent_hold_refresh(sqlite3 *db, const char *name, int seconds, const char *holder);
int agent_hold_release(sqlite3 *db, const char *name, const char *holder);

/* Oldest live-owned non-idle session of this agent — what a drain waits on.
 * Returns its id (and its state into `state`), or 0 when the agent is
 * quiesced. Sessions owned by a dead instance count as idle. */
int64_t agent_busy_session(sqlite3 *db, const char *name, char *state, size_t cap);

/* Rename across both storage domains: the DB cascade above, then the agent's
 * home directory (<agents_dir>/<name>). agents_dir NULL/empty = DB only.
 * Returns agent_rename's codes, plus -5 for split state (disk move failed AND
 * the DB rollback failed — operator repair). Anything <0 other than -5 leaves
 * both domains as they were. */
int agent_rename_full(sqlite3 *db, const char *old_name, const char *new_name,
                      int64_t requesting_session_id, const char *agents_dir);

/* Tag an entry with the JSON array of network hosts its tool run contacted
 * (provenance for query-time untrusted-content wrapping). Returns 0 on ok. */
int db_entry_set_network_hosts(sqlite3 *db, int64_t entry_id, const char *hosts_json);

/* tool_calls status helpers */
typedef struct {
    char *call_id;
    char *name;
    char *arguments;
    int64_t entry_id;
    int64_t iteration_id;
} PendingToolCall;

/* Set tool_call status. resolved_by may be NULL. Returns 0 on success. */
int db_tool_call_set_status(sqlite3 *db, int64_t session_id, const char *call_id,
                            const char *status, const char *resolved_by);

/* CAS dispatch claim: pending → running, so two co-pointed processes (daemon
 * + CLI on the same session) can't both dispatch the same call. Returns 1 if
 * this caller won the claim, 0 if another process already holds it, -1 on db
 * error. */
int db_tool_call_claim(sqlite3 *db, int64_t session_id, const char *call_id);

/* Undo a claim for a call that did NOT dispatch (approval park, child
 * ceiling): running → pending, so the later re-advance can re-dispatch it.
 * CAS — a call that meanwhile completed ('done') is left alone. */
void db_tool_call_unclaim(sqlite3 *db, int64_t session_id, const char *call_id);

/* Mark a tool_call done and record the result entry, keyed by (session_id,
 * call_id). Like db_tool_call_complete_with_result but for callers that hold
 * the session_id rather than the assistant entry_id (sub-agent completion). */
int db_tool_call_complete_by_call(sqlite3 *db, int64_t session_id,
                                  const char *call_id, int64_t result_entry_id);

/* Get pending tool_calls for session. Caller frees with db_tool_call_free_pending. */
PendingToolCall *db_tool_call_get_pending(sqlite3 *db, int64_t session_id, int *out_count);

/* 1 if the session has any tool_call still in flight (status='running' — an
 * async tool dispatched but not yet completed: a forked tool child or a
 * sub-agent). The turn's tool phase isn't done until this returns 0. */
int db_tool_call_any_running(sqlite3 *db, int64_t session_id);

/* Free PendingToolCall array. */
void db_tool_call_free_pending(PendingToolCall *list, int count);

/* Memory: a BLOCK is a named container; a NOTE is one item of text in it.
 * Notes are addressed by row id (never reused, never renumbered). Which
 * agents see a block is the agent_memory_blocks attachment table — a block
 * attached to more than one agent is shared. */
typedef struct {
    int64_t id;
    char *created_by; /* the agent that made it (history, not a permission);
                       * "" for an operator-made block */
    char *label;
    char *description;
    int char_limit;
    int read_only;    /* effective for the agent that asked: block OR attachment */
    char *placement;  /* 'system' (system prompt) or 'context' (per-turn user context block) */
    int64_t created_at;
    int64_t updated_at;
} MemoryBlock;

/* Create a block (created_by = agent_name) and attach it to that agent
 * read-write (agent_name NULL: an unattached block — the operator's path).
 * Returns row id (>0) or -1: invalid label, or the agent already has a block
 * with that label. placement: NULL/"" defaults to 'context' — new memory
 * rides in the per-turn user context block; pass "system" only for stable
 * identity content worth baking into the (cached, once-per-session) system
 * prompt. */
int64_t memory_block_create(sqlite3 *db, const char *agent_name, const char *label,
                            const char *description, int char_limit,
                            const char *placement);

/* The block this agent has attached under that label, or NULL. Caller frees.
 * read_only is the effective flag for this agent. */
MemoryBlock *memory_block_get(sqlite3 *db, const char *agent_name, const char *label);

void memory_block_free(MemoryBlock *mb);

/* Change description and/or placement (NULL = leave as is). 0 ok, -1 on a
 * bad placement or unknown block. */
int memory_block_update(sqlite3 *db, int64_t block_id, const char *description,
                        const char *placement);

/* Operator-only knobs (the dashboard): the size budget and the block-wide
 * read-only flag. No agent tool reaches these. */
int memory_block_set_limits(sqlite3 *db, int64_t block_id, int char_limit, int read_only);

/* Attach a block to an agent (or change an existing attachment's read_only).
 * -1 if the block does not exist or the agent already holds a different
 * block with the same label. */
int memory_block_attach(sqlite3 *db, const char *agent_name, int64_t block_id,
                        int read_only);
int memory_block_detach(sqlite3 *db, const char *agent_name, int64_t block_id);

/* Delete a block with its notes and attachments. */
int memory_block_delete(sqlite3 *db, int64_t block_id);

/* Seed memory blocks from agent JSON config (json_each over $.memory_blocks):
 * {label, description, value, …} creates one, {attach: <block id>} shares an
 * existing one. */
void memory_blocks_seed(sqlite3 *db, const char *agent_name, const char *agent_json_str);

typedef struct {
    int64_t id;
    char *text;
    int64_t updated_at;   /* last time the text changed */
} MemoryNote;

/* Notes of a block, oldest first. Caller frees with memory_notes_free.
 * Sets *count. Returns NULL when the block has no notes (count 0). */
MemoryNote *memory_notes_list(sqlite3 *db, int64_t block_id, int *count);
void memory_notes_free(MemoryNote *list, int count);

/* Append a note. Returns its id (>0) or -1. */
int64_t memory_note_add(sqlite3 *db, int64_t block_id, const char *text);

/* Append only if the block's notes plus this one fit char_limit. Returns the
 * new id, 0 if it would not fit, -1 on error. */
int64_t memory_note_add_guarded(sqlite3 *db, int64_t block_id, const char *text);

/* Replace / delete one note. The block id is part of the key: an id that
 * belongs to another block changes nothing. 0 ok, -1 no such note here. */
int memory_note_set(sqlite3 *db, int64_t block_id, int64_t note_id, const char *text);
/* As memory_note_set, but refuses an edit that would take the block over
 * char_limit (an edit that does not lengthen the note always fits). 0 ok,
 * -1 no such note here, -2 would not fit. The agent's path. */
int memory_note_set_guarded(sqlite3 *db, int64_t block_id, int64_t note_id, const char *text);
int memory_note_delete(sqlite3 *db, int64_t block_id, int64_t note_id);

/* SQL expression rendering one block for the prompt, shared by the two
 * places that show memory (system prompt, user context block) so they cannot
 * drift. Expects `b` = memory_blocks row and `a` = the asking agent's
 * agent_memory_blocks row. A note shows as "[id date] text": the date (UTC)
 * is when its text last changed — a date, not an age, so the rendered prompt
 * stays byte-stable from one day to the next. */
#define MEMORY_BLOCK_RENDER_SQL \
    "char(10) || '### ' || COALESCE(b.label,'') || char(10) ||" \
    "'description: ' || COALESCE(b.description,'') || char(10) ||" \
    "'usage: ' ||" \
    "  (SELECT COALESCE(SUM(length(text)),0) FROM memory_notes n WHERE n.block_id=b.id) ||" \
    "  '/' || b.char_limit || ' chars | ' ||" \
    "  CASE WHEN b.read_only OR a.read_only THEN 'read-only' ELSE 'read-write' END ||" \
    "  ' | placement: ' || b.placement ||" \
    "  CASE WHEN b.created_by IS NOT a.agent_name THEN ' | shared' ELSE '' END || char(10) ||" \
    "COALESCE(" \
    "  (SELECT group_concat('[' || n.id || ' ' || date(n.updated_at,'unixepoch') || '] ' ||" \
    "            n.text, char(10) ORDER BY n.id) || char(10)" \
    "     FROM memory_notes n WHERE n.block_id=b.id)," \
    "  '(no notes yet)' || char(10))"

/* The agent of the session a chat is pinned to. Heap agent_name, or NULL
 * when the chat is not routed. */
char *db_channel_binding_get(sqlite3 *db, const char *channel_name, const char *chat_id);

/* Sum cost_nano for all entries in a session. Returns total nanodollars. */
int64_t session_cost(sqlite3 *db, int64_t session_id);

/* Token rate limiting — returns 1 if under limit (ok to proceed), 0 if
 * exceeded. Sums usage over the last hour across all models; limit is
 * typically cfg->token_rate_limit (<=0 = unlimited). */
int rate_limit_check(sqlite3 *db, int limit);

/* Rolling 24h spend across all sessions, in nanodollars. */
int64_t db_cost_last_24h(sqlite3 *db);

/* Crash recovery, owner-scoped: reclaims only dead-owned stale sessions (owner
 * absent from the processes registry) — any live instance may call it (startup
 * and periodically) without stomping a live peer's in-flight sessions. Resets
 * them to idle and reconciles orphaned tool_calls / llm_jobs / approvals.
 * Returns 0 on success. */
int db_recover_stale_sessions(sqlite3 *db);

/* Turn-start reconciliation: close this session's tool_calls still 'pending' or
 * 'running' with a synthetic error result and resolved_by='stale:turn-start'.
 * Only sound on an idle session, where the turn-join makes such a row
 * impossible in healthy state — see the definition and advance_session's idle
 * branch. Runs inside the caller's transaction. Returns the number closed, or
 * -1 on error. */
int db_reconcile_stale_calls(sqlite3 *db, int64_t session_id);

/* Prune consumed inbox rows older than config 'inbox_retention_sec'. */
void db_prune_inbox(sqlite3 *db);

/* Prune terminal channel_outbox rows older than config 'outbox_retention_sec'. */
void db_prune_outbox(sqlite3 *db);

/* Best-effort WAL truncate checkpoint (call periodically from housekeeping). */
void db_wal_checkpoint(sqlite3 *db);

/* Free MB on the filesystem holding the main DB, or -1 if unmeasurable. */
long db_free_mb(sqlite3 *db);

/* Write a consistent single-file snapshot to `dest` via VACUUM INTO. Refuses
 * to overwrite; unlinks a partial on failure. Returns 0 (and sets *out_bytes,
 * if non-NULL, to the snapshot size) on success, -1 on error (logged). */
int db_backup_to(sqlite3 *db, const char *dest, long long *out_bytes);

/* Run one statement with up to three integer parameters (binding one the
 * statement does not have is a harmless no-op). 0 when it ran to SQLITE_DONE,
 * -1 otherwise; logs nothing. */
int db_exec_ids(sqlite3 *db, const char *sql, int64_t a, int64_t b, int64_t c);

/* Scalar query helpers — single int64 bind on param 1, read column 0.
 * db_scalar_i64: returns column 0 as int64 or dflt if no row / prepare fails.
 * db_scalar_text: returns strdup of column 0 text or NULL. Caller frees. */
int64_t db_scalar_i64(sqlite3 *db, const char *sql, int64_t arg, int64_t dflt);
char *db_scalar_text(sqlite3 *db, const char *sql, int64_t arg);

#endif

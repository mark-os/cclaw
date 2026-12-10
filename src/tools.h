#ifndef CCLAW_TOOLS_H
#define CCLAW_TOOLS_H

/* The tool registry — the dispatch table mapping tool name to handler,
 * parameters schema, policy, and execution recipe (runner + traits).
 * The spine every tool module registers into.
 */

#include "arena.h"
#include "llm.h"
#include "sqlite3.h"
#include <stddef.h>

#define TOOLS_MAX 48

/* Ceiling on a caller-supplied `timeout` argument, shared by every tool that
 * takes one (shell_exec, js_eval, the JS extension tools such as web_fetch).
 * A tool call is one step of a turn, not a background job: past ten minutes
 * the right answer is a detached script, not a longer wait. Requests above the cap are clamped, not
 * refused — the model asked for "long", and it gets the longest we do. */
#define TOOL_TIMEOUT_MAX_SEC 600

/* Resolve a caller-supplied timeout: absent or nonsensical falls back to the
 * tool's default, anything above the ceiling is clamped to it. */
int tool_timeout_clamp(int requested, int def);

/* The timeout a call runs under: its `timeout` argument, else the default the
 * tool's schema declares (properties.timeout.default), else def — each read
 * through tool_timeout_clamp, so the parent holds a tool to the number it
 * advertises. schema may be NULL. */
int tool_call_timeout(sqlite3 *db, const char *args, const char *schema, int def);

/* Tool handler function. Returns heap-allocated result string (never NULL).
 *
 * Failure is signalled EXPLICITLY through *is_error, set at the failure site
 * (tool_fail below does both in one expression). The dispatcher presets it to
 * 0 and writes it straight through to entries.is_error. Result TEXT is
 * free-form: the "error: ..." wording survives only for readability — nothing
 * anywhere parses it (the old strncmp("error:") sniff is gone, and a failure
 * message that doesn't happen to start with that word is still a failure).
 * `is_error` may be NULL for callers outside the dispatcher (tests). */
typedef char *(*ToolHandlerFn)(const char *arguments, void *user_data, int *is_error);

/* Optional destructor for user_data */
typedef void (*ToolFreeFn)(void *user_data);

/* ── Execution recipe ──────────────────────────────────────────────────
 * Each tool carries its own recipe — the dispatcher reads it instead of
 * comparing names. See specs/tool-execution-model.md.
 *
 * The runner says where a call runs:
 * EXEC_INLINE — run on the poll thread (control-flow holdouts that read live
 *               session state or mutate the registry: launch_agent,
 *               check_session, request_config, extension_*).
 * EXEC_THREAD — fire-and-forget detached thread; DB/session-only tools.
 * EXEC_FILE, EXEC_SHELL, EXEC_JS — fork+execve a sandboxed --run-tool child
 *               that runs the file tools, a shell command, or QuickJS. The
 *               value also rides the --run-tool wire and picks what the
 *               child runs (run_tool.c). */
typedef enum { EXEC_INLINE, EXEC_THREAD, EXEC_FILE, EXEC_SHELL, EXEC_JS } ExecRunner;

/* The runners that fork a --run-tool child. */
static inline int runner_is_child(ExecRunner r) {
    return r == EXEC_FILE || r == EXEC_SHELL || r == EXEC_JS;
}

/* The child runners that reach the network through the egress proxy. */
static inline int runner_has_network(ExecRunner r) {
    return r == EXEC_SHELL || r == EXEC_JS;
}

/* NULL-result protocol for EXEC_INLINE tools: a handler returning NULL means
 * it dispatched async work instead of finishing inline.
 * NULL_NONE  — not actually async; NULL is an error ("returned null")
 * NULL_ASYNC — sub-agent launched; dispatch continues per parallel_safe
 * NULL_PARK  — approval gate; session parks awaiting_approval */
typedef enum { NULL_NONE = 0, NULL_ASYNC, NULL_PARK } ToolNullKind;

typedef struct {
    ExecRunner   runner;
    /* iff EXEC_THREAD: rebuilds the tool's ctx around the thread's own db +
     * agent_name (+ session_id for the few tools that need it) and runs the
     * handler. */
    char *(*thread_run)(sqlite3 *db, const char *agent_name,
                        int64_t session_id, const char *args,
                        int *is_error);
    /* Behavioral traits — the recipe is the single declaration site (the old
     * dispatch.c tool_traits[] strcmp table is gone). Defaults (zero) are the
     * safe ones: serial, no interpolation, NULL is an error, not
     * backgroundable — extension-defined tools get exactly these. Serial is
     * the default because models emit ordered calls (shell especially)
     * expecting sequential side effects on the shared workspace. */
    unsigned parallel_safe : 1;  /* sibling calls in one batch may run concurrently */
    unsigned needs_interp  : 1;  /* {{SECRET:X}} resolved to real values at exec time */
    unsigned backgroundable: 1;  /* accepts background:true → job delivery */
    /* A hook may take this tool's calls out of context (turn_edit.c).
     * Set it only on a tool whose purpose is to look something up: a call
     * that exists for its effect is the record that the effect happened, and
     * stays. Synced to tools.droppable, which is what the edit check reads. */
    unsigned droppable     : 1;
    ToolNullKind null_kind;      /* EXEC_INLINE NULL-return protocol */
} ToolRecipe;

/* Single tool entry in the registry */
typedef struct {
    char *name;
    char *description;
    char *parameters_json;
    char *policy_json;
    ToolHandlerFn handler;
    void *user_data;
    ToolFreeFn free_fn;
    ToolRecipe recipe;
} ToolEntry;

/* Tool registry */
typedef struct {
    ToolEntry entries[TOOLS_MAX];
    size_t count;
} ToolRegistry;

/* Initialize an empty registry */
void tools_init(ToolRegistry *reg);

/* Register a tool. Returns 0 on success, -1 if full or name is NULL. */
int tools_register(ToolRegistry *reg, const char *name, const char *description,
                   const char *parameters_json, ToolHandlerFn handler, void *user_data);

/* Lookup a tool by name. Returns pointer to entry or NULL if not found. */
ToolEntry *tools_lookup(ToolRegistry *reg, const char *name);

/* Set a tool's execution recipe (no-op if the name isn't registered). The
 * recipe is the single source of truth for how the dispatcher runs a tool. */
void tools_set_recipe(ToolRegistry *reg, const char *name, ToolRecipe recipe);

/* Sync built-in tool schemas to the DB `tools` table (extension_name=NULL).
 * parameters_json is code-owned: force-overwrite it from
 * the registry. description is DB-editable: fill only if the row is
 * missing/NULL, never clobber. droppable is code-owned too (the recipe flag).
 * Call with a registry holding only builtins
 * (before loading extension tools), so extension rows are never clobbered. */
void tools_sync_to_db(ToolRegistry *reg, sqlite3 *db);

/* Materialize this agent's extension tools from the DB registry into `reg`.
 * Runs the tools⨝agent_extensions⨝extensions join (enabled + published-or-owned)
 * and registers each as a path-based JS tool (handler in the shared store),
 * carrying its policy. `ectx` is a JsEvalCtx* (opaque here to avoid an include
 * cycle). No JS is evaluated — loading is reading rows, not running code. */
void tools_load_extension_tools(ToolRegistry *reg, sqlite3 *db,
                                const char *agent_name, void *ectx);

/* The owning extension's config as {"key":"value",...} — what the tool JS
 * surface's getConfig() reads. Resolved parent-side because the sandboxed
 * --run-tool child never opens the DB; the object crosses as a wire param like
 * every other. Returns "{}" (never NULL, except on OOM/bad args) for a built-in
 * tool or an extension with no config rows. Caller frees. */
char *tool_extension_config_json(sqlite3 *db, const char *tool_name);

/* The same object for an extension named directly — what a hook script's
 * getConfig() reads. "{}" when it declares no settings. Caller frees. */
char *extension_config_json(sqlite3 *db, const char *extension);

/* Free all heap strings in the registry */
void tools_free(ToolRegistry *reg);

/* Registered as the handler for sandboxed tools: the dispatcher never runs
 * those in-process (a child runner goes through the --run-tool broker,
 * which consumes pre-extracted wire params), so any call here is a wiring
 * bug — fail loudly rather than parse arguments. */
char *tool_sandboxed_stub(const char *arguments, void *user_data, int *is_error);

/* Formatted message for tool-handler returns (heap; caller frees). Truncates
 * at 512 bytes — handler messages are short human-readable lines. */
char *tool_errf(const char *fmt, ...);

/* The failure return: marks the call failed (*is_error = 1, NULL-tolerant) and
 * returns the formatted message. Every handler failure site goes through this
 * or sets *is_error itself — status and text leave together, so no reader ever
 * has to guess from the prose. */
char *tool_fail(int *is_error, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

/* tool_errf and tool_fail with the message in the arena. They truncate at
 * 512 bytes like the heap forms, so a handler converted to an arena answers
 * exactly what it did before. is_error is never NULL (a ToolArenaFn's). */
const char *tool_errf_a(Arena *a, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
const char *tool_fail_a(Arena *a, int *is_error, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* A handler that does its work on an arena: every string it builds lives
 * until the call returns, so it has no per-string free and may return from
 * anywhere. Returns the result text — arena memory or a literal, never the
 * caller's to free. NULL is never a result here: the arena hands out NULL
 * when it is out of memory, so a tool whose NULL-result protocol applies
 * (parked, launched async) says so with TOOL_NO_RESULT. is_error is never
 * NULL. */
typedef const char *(*ToolArenaFn)(Arena *a, const char *arguments,
                                   void *user_data, int *is_error);

/* "The work is under way and the answer comes later" — what a ToolArenaFn
 * returns where a ToolHandlerFn would return NULL. Compared by address. */
extern const char TOOL_NO_RESULT[];

/* Run fn on a fresh arena and return its result the way a ToolHandlerFn
 * must: as a heap copy, or NULL for TOOL_NO_RESULT. This is the one way out
 * of the arena — a registered handler is a call to this and nothing else.
 *
 * An arena that ran out of memory answers "out of memory" whatever text fn
 * returned: what was computed on a failed allocation is not to be trusted.
 * TOOL_NO_RESULT is the exception, because by then the approval is parked or
 * the child is running, and a second answer for that call would be wrong. So
 * fn tests a->oom itself before any write: NULL from the arena reads the
 * same as "no such row", and nothing here can undo a write made on it. */
char *tool_arena_call(ToolArenaFn fn, const char *arguments, void *user_data,
                      int *is_error);

#endif

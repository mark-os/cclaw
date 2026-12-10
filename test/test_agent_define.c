/* Unit tests for agent_definition_apply / validate (specs/self-configuration.md) */
#include "agent_config.h"
#include "agent_define.h"
#include "db.h"
#include "test_util.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static sqlite3 *g_db;

static void seed_creator(const char *name, const char *sandbox) {
    db_agent_upsert(g_db, name, NULL, NULL);
    /* Every creator gets a routing list — created agents inherit it (R2). */
    sqlite3_exec(g_db,
        "INSERT OR IGNORE INTO providers(name,base_url) VALUES('p','http://p');"
        "INSERT OR IGNORE INTO models(id,provider_name,model) VALUES('p/m','p','m');",
        NULL, NULL, NULL);
    char q[192];
    snprintf(q, sizeof(q),
        "INSERT OR IGNORE INTO agent_models(agent_name,model_id,pos)"
        " VALUES('%s','p/m',0);", name);
    sqlite3_exec(g_db, q, NULL, NULL, NULL);
    sqlite3_stmt *s;
    assert(sqlite3_prepare_v2(g_db,
        "UPDATE agents SET sandbox=?2 WHERE name=?1", -1, &s, NULL) == SQLITE_OK);
    sqlite3_bind_text(s, 1, name, -1, SQLITE_STATIC);
    sqlite3_bind_text(s, 2, sandbox, -1, SQLITE_STATIC);
    assert(sqlite3_step(s) == SQLITE_DONE);
    sqlite3_finalize(s);
}

static void test_operator_apply(void) {
    sqlite3_exec(g_db,
        "INSERT OR IGNORE INTO providers(name,base_url) VALUES('p','http://p');"
        "INSERT OR IGNORE INTO models(id,provider_name,model) VALUES('p/m','p','m');",
        NULL, NULL, NULL);
    char *err = NULL;
    int rc = agent_definition_apply(g_db,
        "{\"name\":\"Scout\",\"description\":\"scouts\",\"models\":[\"p/m\"],"
        "\"system_prompt\":\"be scouty\",\"sandbox\":\"offline\","
        "\"grants\":{\"tools\":[\"web_fetch\"],\"hosts\":[\".example.com\"]},"
        "\"max_iterations\":7,"
        "\"memory_blocks\":[{\"label\":\"notes\",\"description\":\"d\",\"value\":\"v\"}]}",
        NULL, NULL, GRANT_ORIGIN("seed", 0), &err);
    if (rc != 0) fprintf(stderr, "err: %s\n", err ? err : "?");
    assert(rc == 0);

    sqlite3_stmt *s;
    assert(sqlite3_prepare_v2(g_db,
        "SELECT sandbox, max_iterations, description FROM agents WHERE name='Scout'",
        -1, &s, NULL) == SQLITE_OK);
    assert(sqlite3_step(s) == SQLITE_ROW);
    assert(strcmp((const char *)sqlite3_column_text(s, 0), "offline") == 0);
    assert(sqlite3_column_int(s, 1) == 7);
    assert(strcmp((const char *)sqlite3_column_text(s, 2), "scouts") == 0);
    sqlite3_finalize(s);

    /* Declared grants — and ONLY those: specified means exhaustive
     * (Livermore thread 5). A definition naming tools gets exactly that
     * toolset, no baseline union underneath. */
    assert(grants_contains(g_db, "Scout", "tool", "web_fetch"));
    assert(grants_contains(g_db, "Scout", "host", ".example.com"));
    assert(!grants_contains(g_db, "Scout", "tool", "file_read")); /* no silent baseline */

    /* Memory block seeded — and its $.value seeded as entry 1, since the
     * block itself stores no text. */
    MemoryBlock *mb = memory_block_get(g_db, "Scout", "notes");
    assert(mb != NULL);
    int n_entries = 0;
    MemoryNote *entries = memory_notes_list(g_db, mb->id, &n_entries);
    memory_block_free(mb);
    assert(n_entries == 1);
    assert(strcmp(entries[0].text, "v") == 0);
    memory_notes_free(entries, n_entries);

    /* Duplicate name refused. */
    char *err2 = NULL;
    assert(agent_definition_apply(g_db, "{\"name\":\"Scout\"}", NULL, NULL, GRANT_ORIGIN("seed", 0), &err2) != 0);
    assert(err2 && strstr(err2, "already exists"));
    free(err2);
}

static void test_sandbox_escalation_refused(void) {
    seed_creator("Std", "standard");
    char *err = NULL;
    int rc = agent_definition_validate(g_db,
        "{\"name\":\"Escaper\",\"sandbox\":\"none\"}", "Std", &err);
    assert(rc != 0);
    assert(err && strstr(err, "looser"));
    free(err);

    /* Retired values are invalid, not aliases, and refused before any
     * looseness comparison: 'trusted', and the pre-v71 'host' and
     * 'restricted' a call parked before the upgrade may still carry. */
    static const char *retired[] = { "trusted", "host", "restricted" };
    for (size_t i = 0; i < sizeof(retired) / sizeof(retired[0]); i++) {
        char def[96];
        snprintf(def, sizeof(def), "{\"name\":\"Ghost\",\"sandbox\":\"%s\"}",
                 retired[i]);
        err = NULL;
        assert(agent_definition_validate(g_db, def, "Std", &err) != 0);
        assert(err && strstr(err, "invalid sandbox"));
        free(err);
    }

    /* Equal or tighter is fine. */
    assert(agent_definition_validate(g_db,
        "{\"name\":\"Tight\",\"sandbox\":\"offline\"}", "Std", NULL) == 0);
}

/* "Not looser than the creator" is per column — files, network, nproc,
 * cpu_sec — with a limit of 0 the loosest. One column looser refuses, even
 * when every other is tighter; the refusal names the column. */
/* A creator whose sandbox cannot be read caps nothing by guesswork. The
 * lookup used to answer 'standard' for a failed read, so an offline creator
 * (no network) whose row could not be read was capped as a standard one and
 * could define a child with network. Here the read of agents.sandbox is
 * refused, as a locked or damaged table would refuse it. */
static int deny_agent_sandbox(void *u, int op, const char *tbl, const char *col,
                              const char *dbn, const char *trig) {
    (void)u; (void)dbn; (void)trig;
    return op == SQLITE_READ && tbl && col && !strcmp(tbl, "agents") &&
           !strcmp(col, "sandbox") ? SQLITE_DENY : SQLITE_OK;
}

static void test_unreadable_creator_sandbox_refused(void) {
    seed_creator("Dark", "offline");
    char *err = NULL;
    sqlite3_set_authorizer(g_db, deny_agent_sandbox, NULL);
    int rc = agent_definition_validate(g_db,
        "{\"name\":\"Lit\",\"sandbox\":\"standard\"}", "Dark", &err);
    sqlite3_set_authorizer(g_db, NULL, NULL);
    assert(rc != 0 && err && strstr(err, "could not read"));
    free(err);
}

static void test_sandbox_capped_per_column(void) {
    sqlite3_exec(g_db,
        "INSERT OR REPLACE INTO sandboxes VALUES"
        " ('privdirect','private','direct',64,0),"
        " ('nocap','private','none',0,120),"
        " ('cpu0','private','none',64,0),"
        " ('cpu60','private','none',64,60);", NULL, NULL, NULL);
    static const struct { const char *creator, *child, *col; } rows[] = {
        { "basic",    "standard",   NULL },       /* stricter files and network */
        { "basic",    "none",       "files" },
        { "basic",    "privdirect", "network" },  /* files tighter, network looser */
        { "offline",  "standard",   "network" },
        { "offline",  "nocap",      "nproc" },    /* 0 = no cap, looser than 64 */
        { "offline",  "cpu0",       "cpu_sec" },
        { "offline",  "cpu60",      NULL },
        { "offline",  "offline",    NULL },
        { "standard", "offline",    NULL },       /* a cap under no cap is tighter */
        { "none",     "basic",      NULL },
    };
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        char cname[32], def[128];
        snprintf(cname, sizeof(cname), "Cap%zu", i);
        seed_creator(cname, rows[i].creator);
        snprintf(def, sizeof(def), "{\"name\":\"Kid%zu\",\"sandbox\":\"%s\"}",
                 i, rows[i].child);
        char *err = NULL;
        int rc = agent_definition_validate(g_db, def, cname, &err);
        int ok = rows[i].col ? (rc != 0 && err && strstr(err, "looser") &&
                                strstr(err, rows[i].col))
                             : rc == 0;
        if (!ok) printf("    row %zu: rc=%d %s\n", i, rc, err ? err : "");
        assert(ok);
        free(err);
    }
}

static void test_grants_superset_refused(void) {
    seed_creator("Parent", "standard");
    agent_config_grant(g_db, "Parent", "tool", "web_fetch", 0, GRANT_ORIGIN("operator", 0));
    agent_config_grant(g_db, "Parent", "host", "ok.example.com", 0, GRANT_ORIGIN("operator", 0));

    char *err = NULL;
    int rc = agent_definition_validate(g_db,
        "{\"name\":\"Greedy\",\"grants\":{\"tools\":[\"shell_exec\"]}}", "Parent", &err);
    assert(rc != 0);
    assert(err && strstr(err, "exceeds creator"));
    free(err);

    err = NULL;
    rc = agent_definition_validate(g_db,
        "{\"name\":\"Greedy\",\"grants\":{\"hosts\":[\"evil.example.com\"]}}", "Parent", &err);
    assert(rc != 0);
    free(err);

    /* Subset passes and applies. */
    err = NULL;
    rc = agent_definition_apply(g_db,
        "{\"name\":\"Child\",\"grants\":{\"tools\":[\"web_fetch\"],"
        "\"hosts\":[\"ok.example.com\"]}}", "Parent", NULL, GRANT_ORIGIN("agent_create", 0), &err);
    if (rc != 0) fprintf(stderr, "err: %s\n", err ? err : "?");
    assert(rc == 0);
    assert(grants_contains(g_db, "Child", "host", "ok.example.com"));
}

static void test_extension_gate(void) {
    seed_creator("Extender", "standard");
    sqlite3_exec(g_db,
        "INSERT OR IGNORE INTO agents(name) VALUES('Someone');"
        "INSERT INTO extensions(name, path, owner_agent, published, enabled)"
        " VALUES('privext','/x','Someone',0,1),"
        "       ('pubext','/y','Someone',1,1),"
        "       ('ownext','/z','Extender',0,1)", NULL, NULL, NULL);

    char *err = NULL;
    assert(agent_definition_validate(g_db,
        "{\"name\":\"ExtKid\",\"extensions\":[\"privext\"]}", "Extender", &err) != 0);
    free(err);
    assert(agent_definition_validate(g_db,
        "{\"name\":\"ExtKid\",\"extensions\":[\"missing\"]}", "Extender", NULL) != 0);
    assert(agent_definition_validate(g_db,
        "{\"name\":\"ExtKid\",\"extensions\":[\"pubext\",\"ownext\"]}", "Extender", NULL) == 0);

    err = NULL;
    int rc = agent_definition_apply(g_db,
        "{\"name\":\"ExtKid\",\"extensions\":[\"pubext\"]}", "Extender", NULL, GRANT_ORIGIN("agent_create", 0), &err);
    if (rc != 0) fprintf(stderr, "err: %s\n", err ? err : "?");
    assert(rc == 0);
    sqlite3_stmt *s;
    assert(sqlite3_prepare_v2(g_db,
        "SELECT 1 FROM agent_extensions WHERE agent_name='ExtKid'"
        " AND extension_name='pubext' AND enabled=1", -1, &s, NULL) == SQLITE_OK);
    assert(sqlite3_step(s) == SQLITE_ROW);
    sqlite3_finalize(s);
}

static void test_clone_from(void) {
    seed_creator("Template", "offline");
    agent_config_grant(g_db, "Template", "tool", "web_fetch", 0, GRANT_ORIGIN("operator", 0));
    sqlite3_exec(g_db,
        "UPDATE agents SET description='tmpl', system_prompt='sp',"
        " max_iterations=11 WHERE name='Template'", NULL, NULL, NULL);
    /* A media list too: a clone copies routing for every purpose. */
    assert(sqlite3_exec(g_db,
        "INSERT INTO models(id,provider_name,model,capabilities)"
        " VALUES('p/ears','p','ears','[\"audio\"]');"
        "INSERT INTO agent_models(agent_name,purpose,model_id,pos)"
        " VALUES('Template','audio','p/ears',0);"
        /* and the chat entry's trim numbers and cache lifetime */
        "UPDATE agent_models SET trim_threshold=9000, prune_target=3000, cache_lifetime=300,"
        " reasoning_display='none'"
        " WHERE agent_name='Template' AND purpose='chat';", NULL, NULL, NULL) == SQLITE_OK);

    char *err = NULL;
    int rc = agent_definition_apply(g_db,
        "{\"name\":\"Copy\",\"clone_from\":\"Template\",\"description\":\"copied\"}",
        NULL, NULL, GRANT_ORIGIN("seed", 0), &err);
    if (rc != 0) fprintf(stderr, "err: %s\n", err ? err : "?");
    assert(rc == 0);

    sqlite3_stmt *s;
    assert(sqlite3_prepare_v2(g_db,
        "SELECT description, system_prompt, max_iterations, sandbox"
        " FROM agents WHERE name='Copy'", -1, &s, NULL) == SQLITE_OK);
    assert(sqlite3_step(s) == SQLITE_ROW);
    assert(strcmp((const char *)sqlite3_column_text(s, 0), "copied") == 0);   /* overlay */
    assert(strcmp((const char *)sqlite3_column_text(s, 1), "sp") == 0);       /* cloned */
    assert(sqlite3_column_int(s, 2) == 11);                                    /* cloned */
    assert(strcmp((const char *)sqlite3_column_text(s, 3), "offline") == 0);
    sqlite3_finalize(s);
    assert(grants_contains(g_db, "Copy", "tool", "web_fetch"));
    assert(sqlite3_prepare_v2(g_db,
        "SELECT group_concat(purpose||':'||model_id, ' ' ORDER BY purpose, pos)"
        " FROM agent_models WHERE agent_name='Copy'", -1, &s, NULL) == SQLITE_OK);
    assert(sqlite3_step(s) == SQLITE_ROW);
    assert(strcmp((const char *)sqlite3_column_text(s, 0), "audio:p/ears chat:p/m") == 0);
    sqlite3_finalize(s);
    assert(db_scalar_i64(g_db, "SELECT trim_threshold = 9000 AND prune_target = 3000"
                               " AND cache_lifetime = 300 AND reasoning_display = 'none'"
                               " FROM agent_models"
                               " WHERE agent_name='Copy' AND purpose='chat'", 0, -1) == 1);

    /* Clone laundering refused: creator without the source's grants. */
    seed_creator("Poor", "standard");
    char *err2 = NULL;
    assert(agent_definition_validate(g_db,
        "{\"name\":\"Laundered\",\"clone_from\":\"Template\"}", "Poor", &err2) != 0);
    assert(err2 && strstr(err2, "exceeds creator"));
    free(err2);

    /* Missing clone source refused. */
    assert(agent_definition_validate(g_db,
        "{\"name\":\"NoSrc\",\"clone_from\":\"Ghost\"}", NULL, NULL) != 0);
}

static void test_update_agent(void) {
    /* Provenance: created_by stamped for agent creators, NULL for operator. */
    seed_creator("Mentor", "standard");
    agent_config_grant(g_db, "Mentor", "tool", "web_fetch", 0, GRANT_ORIGIN("operator", 0));
    agent_config_grant(g_db, "Mentor", "host", "api.weather.gov", 0, GRANT_ORIGIN("operator", 0));
    char *err = NULL;
    assert(agent_definition_apply(g_db,
        "{\"name\":\"Pupil\",\"description\":\"orig\",\"system_prompt\":\"v1\","
        "\"sandbox\":\"offline\",\"max_iterations\":9}",
        "Mentor", NULL, GRANT_ORIGIN("agent_create", 0), &err) == 0);
    sqlite3_stmt *s;
    assert(sqlite3_prepare_v2(g_db,
        "SELECT created_by FROM agents WHERE name='Pupil'", -1, &s, NULL) == SQLITE_OK);
    assert(sqlite3_step(s) == SQLITE_ROW);
    assert(strcmp((const char *)sqlite3_column_text(s, 0), "Mentor") == 0);
    sqlite3_finalize(s);
    assert(sqlite3_prepare_v2(g_db,
        "SELECT created_by IS NULL FROM agents WHERE name='Scout'", -1, &s, NULL) == SQLITE_OK);
    assert(sqlite3_step(s) == SQLITE_ROW);
    assert(sqlite3_column_int(s, 0) == 1); /* operator-created */
    sqlite3_finalize(s);

    /* Authorization: stranger refused; missing agent refused. */
    seed_creator("Stranger", "standard");
    err = NULL;
    assert(agent_definition_update_validate(g_db,
        "{\"name\":\"Pupil\",\"description\":\"x\"}", "Stranger", &err) != 0);
    assert(err && strstr(err, "not authorized"));
    free(err);
    err = NULL;
    assert(agent_definition_update_validate(g_db,
        "{\"name\":\"Ghost\",\"description\":\"x\"}", "Mentor", &err) != 0);
    assert(err && strstr(err, "does not exist"));
    free(err);

    /* Typo-hostility: unknown key, bad types, empty update. */
    err = NULL;
    assert(agent_definition_update_validate(g_db,
        "{\"name\":\"Pupil\",\"descripton\":\"typo\"}", "Mentor", &err) != 0);
    assert(err && strstr(err, "unknown field"));
    free(err);
    err = NULL;
    assert(agent_definition_update_validate(g_db,
        "{\"name\":\"Pupil\",\"max_iterations\":0}", "Mentor", &err) != 0);
    assert(err && strstr(err, "positive integer"));
    free(err);
    err = NULL;
    assert(agent_definition_update_validate(g_db,
        "{\"name\":\"Pupil\",\"description\":42}", "Mentor", &err) != 0);
    assert(err && strstr(err, "must be a string"));
    free(err);
    err = NULL;
    assert(agent_definition_update_validate(g_db,
        "{\"name\":\"Pupil\"}", "Mentor", &err) != 0);
    assert(err && strstr(err, "nothing to update"));
    free(err);

    /* Models must resolve within the caller's own list; caps apply against
     * the caller. */
    err = NULL;
    assert(agent_definition_update_validate(g_db,
        "{\"name\":\"Pupil\",\"models\":[\"made-up-model\"]}", "Mentor", &err) != 0);
    assert(err && strstr(err, "not a registered model id"));
    free(err);
    sqlite3_exec(g_db,
        "INSERT INTO providers(name, base_url) VALUES('prov','http://x');"
        "INSERT INTO models(id, provider_name, model)"
        " VALUES('good-model@prov','prov','good-model')", NULL, NULL, NULL);
    /* Registered but outside Mentor's own list → still refused (cap). */
    err = NULL;
    assert(agent_definition_update_validate(g_db,
        "{\"name\":\"Pupil\",\"models\":[\"good-model@prov\"]}", "Mentor", &err) != 0);
    assert(err && strstr(err, "not a registered model id within your"));
    free(err);
    /* Within the caller's list (seed_creator gave Mentor p/m) → OK. */
    assert(agent_definition_update_validate(g_db,
        "{\"name\":\"Pupil\",\"models\":[\"p/m\"]}", "Mentor", NULL) == 0);
    err = NULL;
    assert(agent_definition_update_validate(g_db,
        "{\"name\":\"Pupil\",\"sandbox\":\"none\"}", "Mentor", &err) != 0);
    assert(err && strstr(err, "looser"));
    free(err);
    err = NULL;
    assert(agent_definition_update_validate(g_db,
        "{\"name\":\"Pupil\",\"grants\":{\"tools\":[\"shell_exec\"]}}", "Mentor", &err) != 0);
    assert(err && strstr(err, "exceeds creator"));
    free(err);

    /* Apply: overlay the provided fields, add the grant, keep the rest. */
    err = NULL;
    int rc = agent_definition_update_apply(g_db,
        "{\"name\":\"Pupil\",\"system_prompt\":\"v2 much better\","
        "\"max_iterations\":40,"
        "\"grants\":{\"hosts\":[\"api.weather.gov\"]},"
        "\"reason\":\"first prompt was too vague\"}", "Mentor", 0, &err);
    if (rc != 0) fprintf(stderr, "err: %s\n", err ? err : "?");
    assert(rc == 0);
    assert(sqlite3_prepare_v2(g_db,
        "SELECT system_prompt, max_iterations, description, sandbox"
        " FROM agents WHERE name='Pupil'", -1, &s, NULL) == SQLITE_OK);
    assert(sqlite3_step(s) == SQLITE_ROW);
    assert(strcmp((const char *)sqlite3_column_text(s, 0), "v2 much better") == 0);
    assert(sqlite3_column_int(s, 1) == 40);
    assert(strcmp((const char *)sqlite3_column_text(s, 2), "orig") == 0);       /* kept */
    assert(strcmp((const char *)sqlite3_column_text(s, 3), "offline") == 0); /* kept */
    sqlite3_finalize(s);
    assert(grants_contains(g_db, "Pupil", "host", "api.weather.gov"));

    /* Self-update is authorized (grant self-adds are no-ops by construction). */
    assert(agent_definition_update_validate(g_db,
        "{\"name\":\"Mentor\",\"description\":\"self-described\"}", "Mentor", NULL) == 0);
}

/* Livermore thread 5: silence on tools = the baseline, stated; naming tools
 * = exactly those. And the baseline itself lost its recursive-authority
 * entries (create_agent, extension_publish, secret_create). */
static void test_tools_exhaustive_vs_baseline(void) {
    char *err = NULL;
    /* Silent on tools → baseline applies... */
    int rc = agent_definition_apply(g_db,
        "{\"name\":\"Quiet\",\"models\":[\"p/m\"]}", NULL, NULL, GRANT_ORIGIN("seed", 0), &err);
    if (rc != 0) fprintf(stderr, "err: %s\n", err ? err : "?");
    assert(rc == 0);
    assert(grants_contains(g_db, "Quiet", "tool", "file_read"));
    assert(grants_contains(g_db, "Quiet", "tool", "request_config"));
    /* ...minus the haircut: no birthright agent-minting or credential-minting. */
    assert(!grants_contains(g_db, "Quiet", "tool", "create_agent"));
    assert(!grants_contains(g_db, "Quiet", "tool", "extension_publish"));
    assert(!grants_contains(g_db, "Quiet", "tool", "secret_create"));

    /* Declared tools → exactly the declared set, nothing underneath. */
    rc = agent_definition_apply(g_db,
        "{\"name\":\"Narrow\",\"models\":[\"p/m\"],"
        "\"grants\":{\"tools\":[\"file_read\",\"js_eval\"]}}", NULL, NULL, GRANT_ORIGIN("seed", 0), &err);
    assert(rc == 0);
    sqlite3_stmt *s;
    int ntools = -1;
    assert(sqlite3_prepare_v2(g_db,
        "SELECT count(*) FROM grants WHERE agent_name='Narrow' AND kind='tool'",
        -1, &s, NULL) == SQLITE_OK);
    assert(sqlite3_step(s) == SQLITE_ROW);
    ntools = sqlite3_column_int(s, 0);
    sqlite3_finalize(s);
    assert(ntools == 2);
}

/* Livermore audit: an invalid memory label rejects the whole create at
 * request time — never a silently missing block behind an approved prompt. */
static void test_memory_label_rejected(void) {
    char *err = NULL;
    int rc = agent_definition_validate(g_db,
        "{\"name\":\"Taper\",\"models\":[\"p/m\"],"
        "\"memory_blocks\":[{\"label\":\"THE NEW TAPE\",\"description\":\"d\"}]}",
        NULL, &err);
    assert(rc != 0);
    assert(err && strstr(err, "THE NEW TAPE") && strstr(err, "invalid"));
    free(err); err = NULL;
    /* Missing label is the same refusal, not a crash or a skip. */
    rc = agent_definition_validate(g_db,
        "{\"name\":\"Taper\",\"models\":[\"p/m\"],"
        "\"memory_blocks\":[{\"description\":\"d\"}]}", NULL, &err);
    assert(rc != 0);
    free(err);
}

static void test_bad_input(void) {
    assert(agent_definition_validate(g_db, "not json", NULL, NULL) != 0);
    assert(agent_definition_validate(g_db, "{}", NULL, NULL) != 0);
    assert(agent_definition_validate(g_db, "{\"name\":\"bad name\"}", NULL, NULL) != 0);
    assert(agent_definition_validate(g_db,
        "{\"name\":\"X\",\"sandbox\":\"ultra\"}", NULL, NULL) != 0);
}

/* Sharing a block through a definition: a creator may share only a block it
 * holds itself (otherwise defining a child would read any agent's memory by
 * guessing ids); the share is read-only unless the definition says so. */
static void test_memory_attach(void) {
    seed_creator("Sharer", "standard");
    seed_creator("Stranger", "standard");
    int64_t mine = memory_block_create(g_db, "Sharer", "team", "shared facts", 5000, NULL);
    int64_t theirs = memory_block_create(g_db, "Stranger", "secrets", "private", 5000, NULL);
    assert(mine > 0 && theirs > 0);
    assert(memory_note_add(g_db, mine, "standup at 9") > 0);

    char def[256], *err = NULL;
    snprintf(def, sizeof(def),
             "{\"name\":\"Thief\",\"memory_blocks\":[{\"attach\":%lld}]}", (long long)theirs);
    assert(agent_definition_validate(g_db, def, "Sharer", &err) != 0);
    assert(err && strstr(err, "not a block you have"));
    free(err); err = NULL;
    assert(agent_definition_validate(g_db,
        "{\"name\":\"Thief\",\"memory_blocks\":[{\"attach\":\"team\"}]}", "Sharer", &err) != 0);
    free(err); err = NULL;
    assert(agent_definition_validate(g_db,
        "{\"name\":\"Thief\",\"memory_blocks\":[{\"attach\":987654}]}", NULL, &err) != 0);
    free(err); err = NULL;

    snprintf(def, sizeof(def),
             "{\"name\":\"Mate\",\"memory_blocks\":[{\"attach\":%lld},"
             "{\"label\":\"own\",\"description\":\"d\",\"value\":\"v\"}]}", (long long)mine);
    assert(agent_definition_apply(g_db, def, "Sharer", NULL, GRANT_ORIGIN("agent_create", 0), &err) == 0);
    MemoryBlock *mb = memory_block_get(g_db, "Mate", "team");
    assert(mb && mb->id == mine && mb->read_only == 1);
    memory_block_free(mb);
    mb = memory_block_get(g_db, "Mate", "own");
    assert(mb && mb->read_only == 0);
    memory_block_free(mb);
    /* The operator (no creator) may attach any block. */
    snprintf(def, sizeof(def),
             "{\"name\":\"Auditor\",\"models\":[\"p/m\"],"
             "\"memory_blocks\":[{\"attach\":%lld}]}", (long long)theirs);
    int arc = agent_definition_apply(g_db, def, NULL, NULL, GRANT_ORIGIN("seed", 0), &err);
    if (arc != 0) printf("  operator attach refused: %s\n", err ? err : "?");
    assert(arc == 0);
    mb = memory_block_get(g_db, "Auditor", "secrets");
    assert(mb && mb->read_only == 1);
    memory_block_free(mb);
}

/* v60: every grant a definition writes says where it came from, and the
 * creator-subset rule covers the new 'secret' kind on every path — declared,
 * cloned, and added by update. */
static int64_t grant_count(const char *where) {
    char q[512];
    snprintf(q, sizeof(q), "SELECT COUNT(*) FROM grants WHERE %s", where);
    return db_scalar_i64(g_db, q, 0, -1);
}

static void test_provenance_and_secret_subset(void) {
    sqlite3_exec(g_db, "INSERT INTO approvals(id, session_id, tool_name, state) VALUES"
                       " (31,1,'create_agent','approved'),(32,1,'create_agent','approved'),"
                       " (33,1,'update_agent','approved');", NULL, NULL, NULL);
    seed_creator("Maker", "standard");
    assert(agent_config_grant(g_db, "Maker", "tool", "web_fetch", 0, GRANT_ORIGIN("operator", 0)) == 0);
    assert(agent_config_grant(g_db, "Maker", "secret", "S_ONE", 0, GRANT_ORIGIN("operator", 0)) == 0);
    char *err = NULL;

    /* Declared: a secret the creator holds is passed on, with this origin. */
    assert(agent_definition_apply(g_db,
        "{\"name\":\"Kidd\",\"grants\":{\"tools\":[\"web_fetch\"],\"secrets\":[\"S_ONE\"]}}",
        "Maker", NULL, GRANT_ORIGIN("agent_create", 31), &err) == 0);
    assert(grant_count("agent_name='Kidd'") == 2);
    assert(grant_count("agent_name='Kidd' AND source='agent_create' AND approval_id=31") == 2);
    assert(grant_count("agent_name='Kidd' AND kind='secret' AND value='S_ONE'") == 1);

    /* ...and one it does not hold is refused, naming it. */
    int rc = agent_definition_apply(g_db,
        "{\"name\":\"Kidz\",\"grants\":{\"secrets\":[\"S_TWO\"]}}",
        "Maker", NULL, GRANT_ORIGIN("agent_create", 31), &err);
    assert(rc != 0 && err && strstr(err, "secret:S_TWO exceeds creator's grants"));
    free(err); err = NULL;

    /* Clone: copies are new rows of the new agent — this creation's origin,
     * not the source's history. */
    assert(agent_definition_apply(g_db, "{\"name\":\"Twin\",\"clone_from\":\"Kidd\"}",
        "Maker", NULL, GRANT_ORIGIN("agent_create", 32), &err) == 0);
    assert(grant_count("agent_name='Twin'") == 2);
    assert(grant_count("agent_name='Twin' AND source='agent_create' AND approval_id=32") == 2);
    /* Cloning an agent that holds a secret the creator lacks is refused. */
    seed_creator("Rich", "standard");
    assert(agent_config_grant(g_db, "Rich", "secret", "S_RICH", 0, GRANT_ORIGIN("operator", 0)) == 0);
    rc = agent_definition_apply(g_db, "{\"name\":\"RichCopy\",\"clone_from\":\"Rich\"}",
        "Maker", NULL, GRANT_ORIGIN("agent_create", 32), &err);
    assert(rc != 0 && err && strstr(err, "clone_from grant secret:S_RICH exceeds"));
    free(err); err = NULL;

    /* Update: an approved change to an existing agent. */
    assert(agent_config_grant(g_db, "Maker", "secret", "S_FOUR", 0, GRANT_ORIGIN("operator", 0)) == 0);
    assert(agent_definition_update_apply(g_db,
        "{\"name\":\"Kidd\",\"grants\":{\"secrets\":[\"S_FOUR\"]}}",
        "Maker", 33, &err) == 0);
    assert(grant_count("agent_name='Kidd' AND value='S_FOUR' AND source='approval'"
                       " AND approval_id=33") == 1);
    rc = agent_definition_update_apply(g_db,
        "{\"name\":\"Kidd\",\"grants\":{\"secrets\":[\"S_RICH\"]}}", "Maker", 33, &err);
    assert(rc != 0);
    free(err); err = NULL;

    /* Baseline toolset (no tools declared) carries the origin too. */
    assert(agent_definition_apply(g_db, "{\"name\":\"Plain\"}", "Maker", NULL,
                                  GRANT_ORIGIN("agent_create", 31), &err) == 0);
    assert(grant_count("agent_name='Plain'") > 0);
    assert(grant_count("agent_name='Plain' AND NOT (source='agent_create' AND approval_id=31)") == 0);
}

int main(void) {
    TEST_INIT();
    printf("test_agent_define:\n");
    g_db = test_db_open(":memory:");
    assert(g_db);
    RUN(test_operator_apply);
    RUN(test_sandbox_escalation_refused);
    RUN(test_sandbox_capped_per_column);
    RUN(test_unreadable_creator_sandbox_refused);
    RUN(test_grants_superset_refused);
    RUN(test_extension_gate);
    RUN(test_clone_from);
    RUN(test_update_agent);
    RUN(test_tools_exhaustive_vs_baseline);
    RUN(test_memory_label_rejected);
    RUN(test_memory_attach);
    RUN(test_bad_input);
    RUN(test_provenance_and_secret_subset);
    db_close(g_db);
    printf("\nAll agent_define tests passed.\n");
    return 0;
}

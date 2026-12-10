#ifndef CCLAW_UPDATE_H
#define CCLAW_UPDATE_H

/* `cclaw update` — replace this binary with a newer tagged release.
 *
 * The whole reason this is a verb and not a shell script is the compatibility
 * handshake: schema patches are forward-only, so once a new build opens the
 * database and migrates it, swapping the old binary back is *not* recovery —
 * the old build refuses a database stamped newer than itself. So the candidate
 * is interrogated with `--schema-range` before it is installed, and an update
 * that would strand this database is declined rather than attempted. The
 * database snapshot below stays as a backstop for the other failure (a binary
 * that migrates fine and then dies for an unrelated reason), but it is no
 * longer the primary safety mechanism.
 *
 * Restart rides the supervisor rather than fighting it: a process cannot
 * cleanly re-exec itself mid-turn, so the file is swapped and the daemon is
 * asked to exit — whatever started it (the init respawn loop) brings up the
 * new one.
 */

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include "sqlite3.h"

int update_main(int argc, char *argv[]);

/* Is release `tag` what is running here? Either this build was made from that
 * tag (a binary downloaded by hand knows its own version) or the updater
 * recorded installing it (update.installed_tag — the only name a pre-release
 * or a sideloaded file has). */
int update_is_installed(sqlite3 *db, const char *tag);

/* Release asset name for this build's architecture, or NULL. */
const char *update_default_asset(void);

/* The compatibility decision, split out from the fork/exec around it so it can
 * be tested directly. `range` is a candidate's `--schema-range` line
 * ("min=40 current=51"); `db_version` is the live database's user_version.
 * Returns 1 if that candidate can safely take over this database, else 0 with
 * a human-readable reason in `why`. A NULL/garbage range is a refusal: a
 * binary that cannot state its range is one we cannot reason about. */
int update_schema_ok(const char *range, int db_version, char *why, size_t cap);

/* Periodic "is there a newer release?" check, called from the daemon's poll.
 * Off unless update.check_interval_hours is set. When a new tag appears it
 * queues a note in the default agent's inbox rather than doing anything about
 * it: the agent tells the operator, and installing stays an operator act.
 *
 * Delivery is the inbox specifically, not an entry write — the mid-turn
 * invariant says only LLM output and this turn's tool results reach `entries`
 * mid-turn, and everything else lands at a turn boundary as a user entry.
 * Cheap to call often; it tracks its own due time and no-ops until then. */
void update_check_tick(sqlite3 *db);

/* Wait for a daemon that is not the one identified by (old_pid,
 * old_started_at) to register itself in `processes`. Returns 0 once one
 * appears, -1 on timeout. Exposed for the lifecycle test: this is the exact
 * function `cclaw update` decides a restart by, and two of its bugs were only
 * observable against a real daemon — a connection opened before the restart
 * can sit on a WAL snapshot that hides the new row forever. Identity is
 * instance_id, a fresh token per registration — pid is not identity, since a
 * re-exec keeps it. Takes a db *path*, not a handle, precisely because it
 * must reopen. */
int update_await_restart(const char *db_path, const char *old_instance_id,
                         int64_t since, int timeout_s);

/* Verify a downloaded release asset against the release's checksums.b2 (one
 * "<blake2b-512 hex>  <asset>" line per asset). 1 = listed and matching;
 * 0 = mismatch or not listed, reason in `why`. Exposed for tests. */
int update_checksum_ok(const char *list, const char *asset,
                       const unsigned char *data, size_t len,
                       char *why, size_t cap);

/* `cclaw rollback` — undo the last update entirely: the pre-update snapshot
 * (<db>.preupdate) becomes the database again and <self>.prev the binary. The
 * verb writes a marker (<db>.rollback) and update_rollback_apply performs the
 * swap at a moment when nothing has the database open: the verb itself when
 * no daemon runs, the daemon's shutdown tail, or daemon startup before the DB
 * is opened. Returns 1 applied (a daemon must re-exec: the binary under it
 * changed), 0 no marker, -1 refused or failed with `msg` saying why — the
 * marker is consumed on every path, and a failure leaves nothing half-done. */
int rollback_main(int argc, char *argv[]);
/* Run `path <flag>` and return its first output line (malloc'd), or NULL if
 * it will not run. How a candidate or a kept .prev binary is interrogated. */
char *update_run_capture(const char *path, const char *flag);
int update_rollback_apply(const char *db_path, char *msg, size_t cap);

/* Post-update crash-loop guard — the failure update_await_restart cannot see
 * (a build that starts, then keeps dying after the updater exited). Driven by
 * events, not a clock; the rules are at the top of the section in update.c. */
#define UPDATE_VERIFY_MAX_STARTS 3    /* dead starts in a row = crash loop */

/* Arm the marker (config `update.verify`) — called by update_install after
 * the binary swap. Exposed for tests. */
void update_verify_arm(sqlite3 *db, const char *tag);

/* Write len bytes to path (created or truncated). Returns 0 only when every
 * byte was written AND flushed; on failure errno says why. */
int update_write_file(const char *path, const void *data, size_t len);

/* Count this daemon start: against an armed marker, or with none on the plain
 * `dead_starts` count, whose third start in a row tells the operator and
 * undoes nothing. 0 = carry on. 1 = three
 * dead starts in a row and the previous binary was restored: close the DB and
 * re-exec. 2 = the same after the new build migrated the database but before
 * it ever served, so the whole update goes back with nothing lost: close the
 * DB, call update_verify_rollback, then re-exec. A build that migrated AND
 * served is never undone here (0, operator notified). Daemon-only. */
int update_verify_startup(sqlite3 *db);

/* Apply the rollback update_verify_startup asked for (return 2) — snapshot and
 * previous binary together — and record what happened in whichever database is
 * at db_path afterwards. Call with nothing holding the database open. */
void update_verify_rollback(const char *db_path);

/* An orderly daemon shutdown takes this daemon's start back off an armed
 * marker and off the plain count: a deliberate restart is not a crash. Called
 * on the graceful shutdown path only, while the DB is still open. */
void update_verify_clean_exit(sqlite3 *db);

/* The daemon is about to take work (channels, cron, turns). Records that on an
 * armed marker — from here the database may hold work, so it is never restored
 * automatically — and, once, asks the default agent to tell the operator the
 * update landed. */
void update_verify_serving(sqlite3 *db);

/* A turn finished in session_id. The first one that did not end in an error
 * clears the marker and the plain dead-start count: the build works. Two
 * config reads a turn once both are clear. */
void update_verify_turn_done(sqlite3 *db, int64_t session_id);

#endif

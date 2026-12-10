# Operations — Backup, Restore, Update & Rollback

Durable state has one home: `cclaw.db` (`$CCLAW_DB_PATH`, default
`~/.cclaw/cclaw.db`), with its `-wal`/`-shm` siblings. Backup is copying one
file; restore is swapping it back with the daemon stopped. The one piece of
state *outside* the DB is the secret-encryption key (`<db-dir>/.cclaw_key`).

Implementation: `db_backup_to()` (`src/db.c`) does the snapshot; the
`cclaw backup` verb (`backup_main`, `src/cli_verbs.c`) wraps it; the operator-facing
prompt surface is the shipped `backup-restore` skill
(`templates/docs_backup_restore.md`). Restore is documented here and in the
skill — deliberately not a verb (swapping a live DB would corrupt it). The one
verb that does swap the DB, `cclaw rollback`, exists because it can guarantee
the file is closed when it does (see below).

## Backup — `cclaw backup [dest]`

Writes a consistent single-file snapshot with `VACUUM INTO`:

- **Consistent under a live daemon.** `VACUUM INTO` runs inside a read
  transaction, so it captures committed state including committed WAL content,
  with no torn write. A session caught mid-turn (e.g. `llm_running`) is
  captured as-is; on restore, restart recovery (`db_recover_stale_sessions`,
  see [error-handling.md]) reconciles it — the snapshot only has
  to be internally consistent, which it is.
- **No writer lockout.** WAL lets the snapshot's read transaction coexist with
  a busy writer; a concurrent turn keeps writing while the backup runs.
- **Fail-closed.** Refuses to overwrite an existing destination and unlinks a
  partial snapshot on error.
- **Disk-floor aware.** Refuses when free space is under `disk_min_free_mb`, so
  a backup is never the write that fills the disk.

`dest` defaults to `<db>.backup.<yyyymmdd-HHMMSS>`. Rotation, cadence, and
off-box copying are **policy**, and live in the `backup-restore` skill (a cron
that runs the verb, prunes to N snapshots, optionally copies off-box) — not in
the binary.

## Restore

Manual procedure, daemon stopped:

1. Stop the daemon (`systemctl --user stop cclaw`; for a system install `systemctl stop cclaw` or `/etc/init.d/cclaw stop`; or signal the process).
2. Move the snapshot over the DB: `mv <snapshot> <db>`.
3. **Delete the WAL siblings**: `rm -f <db>-wal <db>-shm`. Mandatory — a stale
   `-wal` from the old DB would be replayed onto the restored file and corrupt
   it.
4. Restart the daemon.

The dead instance's `processes` row ages out on its TTL and its sessions are
reclaimed by `db_recover_stale_sessions` — owner staleness self-heals, no manual
step. State restored from an older snapshot may reference workspace files that
have since changed; that is expected and out of scope (the snapshot restores DB
state, not the surrounding filesystem).

## The key file

`secrets` rows are ChaCha20-Poly1305 ciphertext under `<db-dir>/.cclaw_key`. A
snapshot without that key is unreadable ciphertext — a feature for off-box
copies (credentials don't travel with conversation data). The key is fixed at
install and never rotates, so the rule is: **back up `.cclaw_key` once, at
install, stored separately** from routine DB snapshots. DB + original key on the
same box restores with nothing extra. The scheduled-backup skill reminds the
operator to save the key once rather than copying it beside every snapshot.

## Update — `cclaw update`

`src/update.c`. Pulls the release asset for this architecture from GitHub
(`update.repo`, `update.asset`), or sideloads one with `--file <path>`; both go
through the same rails:

1. **Integrity.** The download is checked against the release's
   `checksums.b2` (BLAKE2b-512, written by `b2sum` in CI; monocypher has
   BLAKE2b and no SHA-256). Mismatch or an unlisted asset refuses; a release
   with no `checksums.b2` is reported and installed unchecked. Integrity, not
   authenticity.
2. **Vet.** The candidate must run (`--version`).
3. **Schema handshake.** The candidate is asked `--schema-range`; a build that
   could not open this database (below its floor, or a downgrade) is refused.
   Patches are forward-only, so "install and see" is not undoable by swapping
   the binary back.
4. **Disk floor.** Refused when the snapshot or the `.prev` copy would take free
   space under `disk_min_free_mb`.
5. **Snapshot.** `<db>.preupdate` via `VACUUM INTO` — one generation, replaced
   each update, refused if it cannot be written. (The schema migration takes
   its own `<db>.v<N>.bak` at the next daemon start, independently.)
6. **Swap.** The running binary is copied to `<self>.prev`, the candidate
   renamed over `<self>` (atomic, same directory).
7. **Restart.** Default: `SIGUSR2` — the daemon shuts down and `exec`s the
   binary now on disk, keeping its pid, so no supervisor ever sees an exit.
   `update.restart_command` overrides it for deployments whose daemon must
   re-read an env file. With no daemon running, the binary is simply in place.
8. **Await.** 90 s for a *new* `processes` row (fresh `instance_id`, polled on
   a fresh read-only connection each second — a connection from before the
   restart can sit on a WAL snapshot that never sees it). **The updater only
   reports.** A daemon that is not back yet is recorded as
   `installed_restart_pending` and nothing is reverted: "no new daemon in N
   seconds" cannot tell a dead build from a slow one (a small box can spend
   longer than that inside a migration), and putting `.prev` back under a
   daemon that was only slow leaves an old binary beside a database it can no
   longer open. If the daemon's pid is gone and nothing replaced it, the
   updater says so loudly.
9. **The guard — the only thing that undoes an update.** It runs on events,
   not on a clock. `update.verify` is armed at install, and then:

   | Event | What it is | Effect |
   |---|---|---|
   | start | a daemon start, counted *before* the schema patches run | an orderly shutdown takes its own start back off, so the count is starts that died, in a row, however far apart |
   | served | the daemon is about to take work (channels, cron, turns) | sticky; from here the database may hold something a human or an agent did. The default agent is asked, once, to tell the operator the update landed |
   | verified | the first LLM turn that the model finished (not an error, not an abort) | the marker is cleared; the guard is over |

   Three dead starts in a row undo the update, under one rule: **an automatic
   undo never discards work.**
   - `.prev` can open the database as it is (no schema change, or the patches
     never ran) → the binary alone goes back. Nothing is lost at any stage.
   - the new build migrated the database and **never served** → snapshot and
     `.prev` go back together, through the `<db>.rollback` marker, applied in
     that same start with the database closed (`crash_loop_rolled_back`). The
     only thing written since the snapshot is the migration; the replaced
     database is still kept as `<db>.failed-<tag>`.
   - the new build migrated the database **and served** → nothing is undone
     (`crash_loop_no_revert`). Restoring the snapshot would make the agent
     forget turns it took, messages it answered and jobs it ran, and then do
     them again. The operator is told directly (a channel notice, no LLM turn
     needed) and `cclaw rollback` shows what it would discard before asking.
     The marker stays armed with a fresh count.

   After an undo the daemon re-execs into the restored build; the bad build is
   kept as `<self>.bad`. There is no time window anywhere in this: an idle box
   reaches `verified` because the "tell the operator" note causes a turn, and a
   box whose model is unreachable simply stays at `ok` with the guard armed.

**Dead starts with no update to blame.** The guard is gone after the first
good turn, and a daemon that starts dying weeks later would be respawned by
its supervisor for ever with nobody told. So the same count is kept always
(config `dead_starts`), by the same events: a start adds one, a clean exit
takes its own start back, and a turn the model finished sets it to zero. The
third start in a row tells the operator, once — a note in the default agent's
inbox and a direct channel notice — and **undoes nothing**: there is no update
to put back. After the notice only a good turn ends the run, so the starts
that follow and a clean restart do not say it again; the note itself asks for
a turn, so a daemon that lives long enough to deliver it clears its own count.
One that dies too fast to deliver anything leaves the line in the daemon log
and a failing `dead starts` line in `--doctor`. "Died" is anything that is not
an orderly shutdown: a crash, a kill, a power cut, a start that exits on a
database it cannot open. While an update's marker is armed the guard owns the
count and this one stands still.

Every exit writes `update.last` (`{tag, at, outcome}`), which `--doctor`
shows: `ok`, `installed_no_daemon`, `installed_restart_pending`, `verified`,
`crash_loop_reverted`, `crash_loop_rolled_back`, `crash_loop_no_revert`,
`rollback_requested`.

**What recovery depends on.** The guard runs at daemon startup, so it only
helps if something starts the daemon again after it dies: a supervisor that
restarts on a non-zero exit (systemd `Restart=on-failure`, an init script's
respawn loop). cclaw does not supervise itself. Two things in the binary keep
that contract honest: a daemon whose re-exec fails exits non-zero (a
supervisor reads 0 as "stopped on purpose" and stays down), and the updater
checks the pid it signalled and warns when the daemon is gone with nothing in
its place. A daemon that is alive but hung never trips a crash counter; that
is the supervisor's watchdog to catch, not this guard's — though it also never
reaches `verified`, which `--doctor` shows.

### What version is this

`cclaw version` (or `--version`) prints `cclaw <version> (<commit>, <date>)`.
The version is the git tag the binary was built from, read at build time by
`git describe` and kept nowhere else: `v0.8.0` on a tag, `v0.7.3-41-g1a2b3c4`
between tags, with `-dirty` when the tree had uncommitted changes. So a
binary downloaded by hand knows its release with no database, and a build
that is not a release never names one. The release workflow passes the tag in
(`VERSION`), because its clone has no tags to describe, and fails the build
if the binary then reports anything else.

`update.installed_tag` is a different fact: what `cclaw update` last
installed. It is the only name a pre-release (`pre-<seq>`, numbered at
publish time) or a sideloaded file has. A release counts as already installed
when either one names it (`update_is_installed`).

## Pre-release channels — `cclaw publish`

Releases are for milestones; most changes ship incrementally. A **channel** is
a directory of builds outside GitHub — local (`file:///var/lib/cclaw/channel`)
or any static https host (an R2 bucket) — and a box follows one by setting
`update.channel`. Empty means GitHub releases via `update.repo`, as before.

    cclaw publish --keygen                 # once: ~/.config/cclaw/publish.key, prints the pubkey
    make && ./build/cclaw publish --notes "what changed"   # every incremental build

Each publish is `pre-<seq>`, seq+1 of the last. The directory holds
`manifest.signed` (line 1: EdDSA signature over the rest; rest: JSON with
seq, version, commit, dirty, branch, notes, and per-asset file/BLAKE2b/size)
and the binaries it names (`cclaw-linux-arm64-<seq>`, last `--keep` kept).
Binary first, manifest last by atomic rename, so a reader sees one whole
release or the previous one. Dirty trees are publishable — `--version` says
`<commit>-dirty` and the agent's notice says so — because the incremental
loop is the point; seq, not the commit, is the identity.

**Trust is the signature, not the transport.** `update.pubkey` is required
for every channel, so a writable bucket or a file planted in the spool offers
nothing the publisher's key did not sign; the manifest's BLAKE2b then binds
the binary to it. The signing key never goes on a box that only follows.

**Notice → approval → install.** A `file://` channel is a `stat` per DB poll
(inode + ns mtime, so two publishes in one second are both seen) and re-read
only on change; an `https://` channel waits out `update.check_interval_minutes`
(or `_hours`). A newer seq than `update.installed_tag` drops one note in the
default agent's inbox; the agent offers `install_update` with `tag: pre-<seq>`;
approval runs `cclaw update --tag pre-<seq>`, which installs only the
channel's *newest* build (a stale tag is refused) through `install_candidate`
— the same schema handshake, snapshot, atomic swap, restart and crash-loop
revert as a release. `cclaw rollback` undoes it the same way.

**Serving over https.** Upload the binary, then `manifest.signed`, to any
static host — `scripts/channel_sync_r2.sh <dir> <bucket>[/prefix]` does it for
R2 with wrangler — and point boxes at its public URL. Only https is accepted.

## Rollback — `cclaw rollback [--yes]`

Undoes the last update *entirely*: `<db>.preupdate` becomes the database
again, `<self>.prev` the binary. This is the way back from a build that
migrated the database and then turned out to be bad, where `.prev` alone would
refuse the migrated file. The guard does the same thing on its own only while
doing so discards nothing — a build that never got as far as serving. Once
the build has taken work, going back means throwing some of it away, and that
is a decision: this verb, which says what will be discarded and asks.

The verb prints the whole plan before asking — snapshot schema version and
age, how many `entries` written since the snapshot will be discarded, which
build comes back — and confirms on a tty (`--yes` for scripts). It then writes
a marker, `<db>.rollback` (two lines: where the current database goes, which
binary to restore), and the swap itself happens at whichever of three moments
comes first, each one a point where **nothing has the database open**:

- in the verb itself, when no daemon is running;
- in the daemon's shutdown tail, after `db_close()` (the verb signals the
  daemon with `SIGUSR2` or `update.restart_command`, then waits for a
  `processes` row born *after* it asked — the restored database carries an
  older row, possibly with the same pid);
- at daemon startup, before `db_open()` — which is what catches a marker left
  by a daemon that never came back.

Applied by `update_rollback_apply()`, which is only ever run by the build on
disk — the *new* one, the one that knows the protocol — and then `exec`s the
restored build. Order: database first (`<db>` → `<db>.failed-<tag>`, with its
`-wal`/`-shm`; `<db>.preupdate` → `<db>`), binary second (`<self>` copied to
`<self>.bad`, `<self>.prev` renamed over `<self>`). The wrong order would leave
an old binary beside a migrated database — the one state that cannot start;
this order's worst case (old database, new binary) merely migrates again at
the next start. Preconditions are checked before anything moves, the marker is
consumed on every path, and a failure leaves nothing half-done.

Nothing is deleted: `<db>.failed-<tag>` keeps what the new build wrote, and
`--doctor`'s `[update]` section lists every leftover (`.prev`, `.bad`,
`.preupdate`, `.v<N>.bak`, `.failed-*`, a pending `.rollback`) with a plain
answer to "can I delete this?".

[error-handling.md]: error-handling.md

## Compaction and hooks — `--doctor`

`cclaw --doctor`'s `[compaction]` section says, per agent, what keeps its
sessions under the trim threshold — the bundled script (the `compaction`
extension), another extension's awaited `ContextThreshold` hook, or the
fallback trim alone (WARN when that is because a context hook was turned
off) — how many times in a row its script has just failed, and the newest
edit a compaction made on any of its sessions (the trim's, or a
`ContextThreshold` or `CacheExpiring` hook's: who, when, tokens before and
after, which session). Then every hook, of any event, that three failures in
a row turned off — extension, event, script — with the ways to turn that one
hook back on, the same ones the default agent's inbox note gives: the
explorer's **Turn back on** on the extension's page; the `UPDATE` for that
row (extension, event and path) to run with `cclaw sqlite3 --write`; and,
for an extension an agent owns, promoting it again (the bundled `compaction`
has no owner and is not offered that). See [hooks.md](hooks.md#failures)
and [turn-edit.md](turn-edit.md#cs-trim).

The log has one line per hook run (`hook <event> ext=<name> outcome=…`) and
one per trim (`trim session=… source=fallback turns=… iterations=…
tokens=…->… threshold=… target=…`).

### Upgrading to schema v68

- **The 1-hour prompt cache on Anthropic.** Every Anthropic `chat` routing
  entry gets `cache_lifetime` 3600, which sends the 1-hour cache marker. A
  cache write then costs 2× base input instead of 1.25×; an agent whose
  turns come minutes apart reads it back instead of writing it again. Set
  300 on an entry to keep the 5-minute marker
  ([providers.md](providers.md#anthropic-messages)).
- **Removed and renamed config keys.** `context_threshold`,
  `compaction_target`, `compaction` and `save_reasoning` are gone, and
  `turn_settled_timeout` is now `hook_timeout`. Their rows leave the
  `config` table at the first start; **a value set for
  `turn_settled_timeout` is not carried over** — set `hook_timeout` again if
  it was raised. `CCLAW_*` env vars for the old names are ignored.
- **Where the thresholds went.** When a session is trimmed and how far are
  `trim_threshold` and `prune_target` on the routing entry, empty by
  default: half the model's window, and half of that
  ([memory.md](memory.md#the-thresholds)).
- **Compaction is the `compaction` extension**, installed and attached to
  every agent at the first start. Switching it off for an agent leaves that
  agent on the fallback trim (`extensions/compaction/README.md`).
- **Reasoning text is kept by default** (`reasoning_display` `summary`
  on every entry); set `none` on an entry to stop storing it.
- A session caught in the removed `compacting` state goes `idle`.

## The dashboard — `/admin` and `/admin/data`

`cclaw dashboard` prints two links with the token: `<base>/admin?token=…`
(the admin panel: what needs you, what each agent can do, what it did) and
`<base>/admin/data?token=…`. An admin can also send `/admin` to an agent in a
direct message and gets the first link; in a group the agent declines, because
the link is the operator's credential. Opening either link once puts the token
in a cookie; after that both pages work in that browser.

**The web server listens on `web_bind`, `127.0.0.1` by default** — this
machine only. The pages are plain HTTP and the link carries the token, so the
safe ways to reach them from elsewhere are a tunnel (`ssh -L
8080:127.0.0.1:8080 <box>`) or a reverse proxy that adds TLS, with
`web_public_url` set to the address people then use. `web_bind = 0.0.0.0`
listens on every interface, for a network you trust (a home LAN, a VPN);
webhooks from a channel provider need that or a proxy too. Both keys take
effect when the daemon restarts; a `web_bind` that is not one IPv4 address
stops the web server from starting, with a line in the log.

`/admin/data` is the data explorer:
every table, what each column means and how rows link, and the operator's
actions where the thing is shown — grants, copying an agent, model lists,
sessions on chats, providers and models, memory, chat and channel settings,
approvals, secrets. Each action is a named request the server checks as the
CLI would; each write is in the change log with actor `dashboard` and context
`act:<action>`. The page and its JSON API (`/admin/api/`) are described in
[explorer.md](explorer.md).

## Shared files — `/share`

`share_file` (an agent tool, not in the default grants) puts one workspace
file behind a link: `<base>/share/<token>/<name>`, valid for the hours asked
(default 24, capped by `share_max_hours`). It exists for what a chat
attachment cannot carry — `channel_send`'s `file` is the direct way to show
someone a picture. State is one row in `shares`
([schema.md](schema.md#shares)); nothing is copied.

- **`<base>` is `web_public_url`** when set, else `http://<web_bind>:<web_port>`
  (the first non-loopback address when `web_bind` is `0.0.0.0`). A daemon reached through
  a tunnel or a reverse proxy has no way to know that address, so the
  operator states it: `web_public_url` is the base of every link the daemon
  hands out, `/admin` included.
- **The token is the only authentication.** The link is meant to be opened
  by whoever it was given to. Anything that is not a live share — unknown,
  malformed, expired — gets the same 404.
- **The path is re-checked on every request.** The agent can still write its
  workspace, so the server opens the stored path, asks the kernel where the
  descriptor really is, and serves it only if that is still the stored path.
  A file replaced by a symlink, or a directory swapped on the way, is a 404,
  not the new target.
- **An agent's file never runs as a page.** `/admin` is on the same origin.
  Images and PDFs (recognized by their bytes) and text are shown inline,
  everything else is a download; every response carries
  `Content-Security-Policy: sandbox`, `X-Content-Type-Options: nosniff` and
  `Cache-Control: no-store`. An HTML file is served as `text/plain`.

## Change log — who changed the configuration

Every change to the configuration tables (`agents`, `grants`,
`agent_models`, `providers`, `models`, `secrets`, `channel_chats`) is
recorded in the
`change_log` table by triggers, so no write path — an agent's approved
request, the dashboard, a CLI verb, `cclaw sqlite3 --write` — can skip it.
Shape and rules: [schema.md](schema.md#change_log). Rows are kept forever and
are append-only (cclaw never updates or deletes one; triggers refuse it).

Reading it (read-only, so it works on a live box):

```sh
cclaw sqlite3 ~/.cclaw/cclaw.db "SELECT datetime(at,'unixepoch'), actor,
  context, table_name, action, row_key, old_values, new_values
  FROM change_log ORDER BY id DESC LIMIT 20"
# everything one approval changed
cclaw sqlite3 ~/.cclaw/cclaw.db "SELECT * FROM change_log WHERE context='approval:41'"
```

- **actor** names the database handle that wrote: `daemon` (the event loop),
  `cli` (an operator verb or an interactive `cclaw` session), `dashboard`
  (the web server), `sqlite3` (`cclaw sqlite3 --write`), and the daemon's own
  worker handles (`llm_worker` — a model's health status flipping, say).
- **context** groups rows written for one reason: `approval:<id>` on every
  row the daemon changed while applying that approval (including a
  grant-from-history, which first records its own approved row);
  `schema:v60` for the v60 migration's grants.
- **Only settings are logged.** Counters, timestamps, health cooldowns and
  leases change all the time and are not configuration; which column is
  which is one list in `src/change_log.c`. A model's `status` is a setting,
  so healthy/degraded/disabled transitions do appear. For a chat, the pin
  (`session_id` — a `/new` is a line), `delivery_mode`, `tool_filter` and
  `guidance` are settings; what traffic shows (title, last message, …) is not,
  though a chat the gate records for the first time is an `insert` line
  (actor `daemon`).
- **Secret values never appear** — not the plaintext, not the ciphertext. A
  `secrets` row records its name, scope and source, and that the value was
  set or changed.
- **A plain system `sqlite3` cannot write a logged table** — the triggers
  call `cclaw_actor()`, which only cclaw defines, and the write fails with
  "no such function: cclaw_actor". That is deliberate: use
  `cclaw sqlite3 --write`, which is logged as `sqlite3`. Reading and writing
  other tables with any sqlite3 still works.

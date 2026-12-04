# sqlite() in js_eval

A script in `js_eval` (or an extension tool handler) opens a SQLite database
file and queries it. Rows stay in the file, so the data can be far bigger
than the 8 MB js heap; only what a query returns enters the script. The code
is `src/qjs_sqlite.c`; the surface the model reads is `help('sqlite')` and
`help('db')`, generated from `API_SPEC` in `templates/js_prelude.js`.

It exists only in the eval host. The channel runner does not have it.

## API

| Call | Returns |
|---|---|
| `sqlite(path, {readonly}?)` | A handle. The `path` is a file in the workspace, or a path the agent may write to (read, with `readonly: true`), or `':memory:'`. A grant must cover the file's directory: SQLite looks beside the file for its `-journal` and `-wal`, and a grant of the file alone does not let it. A missing file is created unless `readonly` is set. At most 4 handles are open at once in one call. Opening a database in WAL mode converts it: the file on disk changes to rollback mode and its `-wal` is removed, with every committed row kept (WAL, below). That is refused (busy) while another program has the file open, and a read-only open of a WAL database is refused, before SQLite reads anything: open it without `readonly`, or copy it and its `-wal` into the workspace with `fs.copyFile` and open the copy. |
| `db.query(sql, params?, {limit}?)` | The rows of one statement, as objects keyed by column name. The default `limit` is 1000 rows and the most is 5000. More rows than the limit, or more than 2 MiB of values, throws. |
| `db.exec(sql, params?)` | `{changes, lastInsertRowid}`. Without `params` the text may hold several statements; with `params` it must hold exactly one. |
| `db.transaction(fn)` | What `fn(db)` returns. It runs between `BEGIN IMMEDIATE` and `COMMIT`; if `fn` throws, it rolls back and rethrows. This is prelude JS. |
| `db.close()` | Closes the handle; calling it again is harmless. A handle left open is closed when the call ends. |

Script code that runs inside a `query` or `exec` (a getter or `Proxy` in
`params` or the options) may not use that handle: `close`, `query` and
`exec` on it throw a `TypeError` that says so, and an error the getter
itself throws is the one the call throws. Another handle may be used.

**Parameters.** `params` is an array for `?` placeholders or an object for
`:name` placeholders, and the count must match exactly.

| JS value | Binds as |
|---|---|
| An integer number within ±(2^53−1) | an integer |
| Any other finite number, including `-0` | a real |
| `NaN`, `±Infinity` | a `RangeError` |
| A `BigInt` | an int64; outside that range it is a `RangeError` |
| A string | UTF-8 text (a lone surrogate becomes U+FFFD) |
| A boolean | 0 or 1 |
| `null` or `undefined` | `NULL` |
| Bytes (`Uint8Array`, `ArrayBuffer` or `DataView`) | a blob |
| A `Date`, object or array | a `TypeError` that names `toISOString()` or `JSON.stringify` |

**Results.**

| SQLite value | JS value |
|---|---|
| An integer | a number; beyond 2^53 it is a decimal string, because `JSON.stringify` cannot render a `BigInt` |
| A real | a number |
| Text | a string; malformed UTF-8 becomes U+FFFD |
| A blob | a `Uint8Array` on the js heap |
| `NULL` | `null` |

**Built in.** FTS5, the JSON functions, and `readfile(path)` in SQL.
`readfile` is named after the sqlite3 shell's function and returns the same
things: the file's bytes as a BLOB, `NULL` for a missing file, and
`SQLITE_TOOBIG` above 2 MiB. Unlike the shell's version, a file the sandbox
refuses is an error rather than `NULL`. There is no `writefile`.

`json_each(readfile('x.json'))` works on SQLite 3.53. A BLOB that is not
valid JSONB is parsed as JSON text, and a file whose bytes happen to be
valid JSONB is read as JSONB. `json_each(CAST(readfile(p) AS TEXT))` is the
strict form.

**Teaching errors.** Names from other libraries throw an error that names
the call that works: `db.prepare/all/get/run/execute`, `require('sqlite3')`,
`new Database()`. An unknown option throws with the option list.

## Threat model

Under `FE_CODE` (no namespace and no Landlock), `sandbox_path_check` in
cclaw's own code is the only wall between the child and the rest of the
filesystem. SQLite opens files on its own: journals, temporary files, an
ATTACHed database, the `-shm` of a WAL database. `qjs_sqlite.c` therefore
puts every file SQLite touches through that check, and shuts every SQL
route to a second file. The same guards are on under every enforcer.
Landlock and the mount namespace add a kernel wall beneath them.

`cclaw.db` and `.cclaw_key` are refused by resolved path and by inode
(`confine_arm`), so a hard link to either is refused too.

| SQLite mechanism | Guard |
|---|---|
| The main database file | The path check runs in `pre_open`, which also refuses a symlink and, through `fs_open_read`, anything that is not a regular file. The file is then opened with `SQLITE_OPEN_NOFOLLOW` through the `cclaw_sandbox` VFS. |
| Every `xOpen`, `xDelete` and `xAccess` call | The VFS runs `sandbox_path_check` (a write check when opening read-write or deleting) and requires a regular file or a missing one: no symlink, no FIFO, no device. A refused `xAccess` returns `SQLITE_IOERR_ACCESS`, never "absent", so a hot journal is never skipped. |
| `xFullPathname` | The unix VFS resolves symlinks component by component. Our VFS runs the path check on the name first (the unix VFS `lstat`s and `readlink`s every component), turns `SQLITE_OK_SYMLINK` into `SQLITE_CANTOPEN_SYMLINK`, so a path with a symlink anywhere in it is refused, then runs the path check on the result. The journal name SQLite derives from that result is therefore checked as itself. |
| The rollback journal (`-journal`) | The `xOpen`, `xAccess` and `xDelete` checks above. A journal that is a symlink, a FIFO, or a hard link to the DB or key makes the open fail. |
| WAL (`-wal`, `-shm`) | `unixOpenSharedMemory` opens `-shm` with `open(2)`, out of reach of the VFS, so no `-shm` may ever be opened. One wall does it: the io methods the VFS gives every file are version 1, with no `xShm*` methods. SQLite then treats WAL as unsupported (`sqlite3PagerWalSupported`) unless the pager is in exclusive locking mode, where it keeps the wal-index in heap memory and calls no `xShm*` method. Only the open sets exclusive mode: `locking_mode` and `journal_mode = ...` are refused to SQL. A database whose header says WAL (byte 19 = 2, in at least 20 bytes) is converted when opened read-write (`wal_convert`): exclusive locking mode; the schema read, which takes the exclusive lock first (another program with the file open makes it `BUSY`) and opens the `-wal` through the VFS (the path check for writing, a regular file, at most the journal cap); `journal_mode = DELETE`, which checkpoints every frame through the capped VFS, deletes the `-wal` once all are in and rewrites the header; then normal locking, the lock let go by the next read, before `sqlite()` returns. That is the only time the VFS deletes a `-wal`, and only that one, and the only time its reads check the call's deadline (SQLite's recovery and checkpoint run inside one VM step, where the progress handler does not). A failure (busy, the byte caps, a corrupt `-wal`, the deadline) leaves the database and its `-wal` as a normal SQLite reads them: SQLite deletes the `-wal` only after the whole checkpoint, and `NO_CKPT_ON_CLOSE` keeps the close from trying again. A read-only open of a WAL database, or a read-write one of a file the open could not write, is refused in `pre_open`, before SQLite sees the file, with the way out. A `-wal` beside a file with a rollback-mode header (SQLite would read it as WAL) makes the open fail, and the VFS does not delete it: SQLite deletes one beside an empty file, even on a read-only open, and that file is not the handle's. Then the script is told a `-wal` is beside it, where the path check lets the VFS look at that name. |
| The super-journal | Refused in `xOpen`. ATTACH, which writes one, is refused, but a hot journal can name one without it: rolling the journal back makes SQLite open the file it names (and, if it is in the workspace, delete it). The refusal makes that open fail, and the named file is left alone. |
| Temporary files (sorter spill, temp tables, statement journals) | The VFS names the file itself: `$TMPDIR/cclaw-sql-<16 hex>`. `TMPDIR` is the scratch directory under `FE_CODE` and `FE_LANDLOCK`, and `/tmp` (the scratch bind) in the namespace. The name passes the path check, is drawn again while a file of that name exists (`unixOpen`, refused by `O_EXCL`, would open the existing file read-only and unlink it), and is opened with `O_EXCL`; an open that comes back read-only is refused. SQLite's own search, which falls back to `/var/tmp`, `/usr/tmp`, `/tmp` and `.`, is never used. If `TMPDIR` is unusable or not absolute, no file is made and the statement fails. The name lives in the tail of the file object, with four NULs on each side as an `sqlite3_filename` has, for the file's whole life (D14). `temp_store` and `temp_store_directory` stay refused. The temporary files of the process hold at most 256 MiB together (Bounds). |
| URI file names (`file:x?vfs=unix`) | `SQLITE_CONFIG_URI` is off in the child, `SQLITE_OPEN_URI` is never passed, and a path starting with `file:` is refused. |
| Another VFS | `cclaw_sandbox` is the default VFS in the child, and only it is named at open. It has no `xDlOpen` and no `xSetSystemCall` (`iVersion` 2). |
| `ATTACH`, `DETACH`, `VACUUM`, `VACUUM INTO` | The authorizer denies `SQLITE_ATTACH`/`DETACH`; `VACUUM` runs an ATTACH of its own, so it is stopped too. `SQLITE_LIMIT_ATTACHED` is 0, and `ATTACH_CREATE`/`ATTACH_WRITE` are 0. |
| Extensions | The build has `-DSQLITE_OMIT_LOAD_EXTENSION` (D10), so `load_extension()` does not exist. `DBCONFIG_ENABLE_LOAD_EXTENSION` is 0 and the authorizer denies the name. |
| Virtual tables | Only `fts5` and `fts5vocab` may be created. The `pragma_*` table-valued functions pass the PRAGMA allowlist. |
| PRAGMAs | An allowlist. Read only: `page_count`, `page_size`, `freelist_count`, `encoding`, `journal_mode`, `max_page_count`, `data_version` (FTS5 reads it). With a name argument: `table_info`, `table_xinfo`, `table_list`, `index_list`, `index_info`, `foreign_key_list`, `integrity_check`, `quick_check`. Read or set: `foreign_keys`, `user_version`, `application_id`, `case_sensitive_like`, `recursive_triggers`, `defer_foreign_keys`. Everything else is denied. |
| A hostile file's schema | `DEFENSIVE` on, `TRUSTED_SCHEMA` off, `WRITABLE_SCHEMA` off, `mmap_size = 0` (no SIGBUS from a file truncated underneath). The statement limits (Bounds) are set before the schema is read, so its `CREATE` statements are parsed under them: a file with a table of more than 256 columns, an expression deeper than 100 or a statement over 256 KiB does not open. A view or trigger that reaches for a refused PRAGMA or function stays refused when it fires. |
| `readfile()` | `fs_open_read`: the path check, regular files only (a FIFO is refused without blocking), the 2 MiB length limit, SQLite's allocator, and a deadline check every 256 KiB. It reads to the end of the file, not to the size `stat` gives (a file in `/proc` says 0). It is `SQLITE_DIRECTONLY`, so nothing in an opened file's schema can call it: a view, trigger, `CHECK`, generated column, `DEFAULT` or index there is refused, most of them at the open. A `TEMP` view or trigger the script creates itself can call it, which reaches nothing the script could not read by calling it directly. |

### Bounds

| Bound | Value | Mechanism |
|---|---|---|
| SQLite's heap | soft = `js_heap_mb`, hard = 2 × `js_heap_mb` | `sqlite3_soft/hard_heap_limit64`, process-wide, set only in the `--run-tool` child (D13). Running out is a `NOMEM` whose message names an index or a LIMIT. |
| Page cache | 2 MiB per handle (main and temp) | `cache_size = -2000` |
| File size | 64 MiB per database file, a little more for its rollback journal (64 MiB + 1/32, room for a copy of every page); a `-wal` larger than the journal cap is not opened, so a conversion reads at most that | The VFS: a write or truncate that would take the file past its cap is `SQLITE_FULL`, whatever SQLite's page count says (a page size changed under the handle or a hot journal's page count lifts that). A file already past the cap opens and reads, and cannot grow. `max_page_count` = 64 MiB / page size (main and temp) gives the same error earlier. |
| Temporary files | 256 MiB live, all of them in the process together (4 × the database cap) | The VFS counts each temporary file's extent (sorter spill, temp tables, statement journals, the transient tables of `DISTINCT`, `UNION` and `GROUP BY`) and refuses a write past the total with `SQLITE_FULL`; a closed file gives its share back |
| One value | 2 MiB | `SQLITE_LIMIT_LENGTH` |
| Statement text | 256 KiB | `SQLITE_LIMIT_SQL_LENGTH` |
| Rows returned | 1000, at most 5000; 2 MiB of values | checked in `collect_rows`, column by column before each value is built |
| Open handles | 4 per call | `open_count` |
| Time | the call's deadline, then the broker's kill | A progress handler runs every 10000 VM steps and interrupts at the deadline, reported as the call's timeout (at the open too). It runs only between VM steps: work inside one step (`instr`, `replace` or `trim` over 2 MiB values, an FTS5 `'rebuild'`, the sort of a `CREATE INDEX`) or while a statement is prepared (a long chain of views) does not reach it, and is ended by the broker's kill at the call's timeout, at most 600 s of CPU. A busy handler backs off as `db.c` does and gives up after 5 s, or sooner if the call has less time left. During a WAL conversion every read checks the deadline. |

### What is left (residual risk)

- **A SQLite memory-safety bug is an escape under `FE_CODE`.** A hostile
  database file (one a script downloaded, say) is parsed by SQLite in the
  child. Under `FE_CODE` the child has no kernel wall, so a bug that gives
  code execution reaches everything the agent's uid can. Under Landlock or
  the namespace it is held by the kernel. The sanitizers in CI and the
  hostile-file table in `test_qjs_sqlite` cover only the inputs they feed.
  Converting a WAL database widens this: before it, no `-wal` was ever
  read, and now SQLite's WAL recovery and checkpoint parse a `-wal` the
  script may have crafted. The size cap, SQLite's checksums and the
  deadline bound that work; they do not make it memory-safe.
- **Check-then-open race.** Like every `FE_CODE` file call, the path check
  and the `open(2)` are two steps. A concurrent call by the same agent that
  swaps a symlink in between can pass the check. Landlock closes this
  (`FE_LANDLOCK`).
- **Disk is bounded per handle and per process, not per workspace.** Four
  handles may each fill a 64 MiB database (and its journal, while a
  transaction is open) besides the 256 MiB of temporary files, and the next
  call starts again; `fs.appendFile` has the same reach. The temporary-file
  cap (D14, which first left them to the deadline alone) keeps one call
  from filling the scratch disk, which on a one-partition host is the
  daemon's disk too.
- **A hard link to the key or DB placed in the workspace from outside** is
  readable in the mount namespace, which masks by path. The path check's
  inode match refuses it under `FE_CODE` and `FE_LANDLOCK`. The child
  cannot make such a link (specs/sandbox.md).
- **Files `open` (sandbox `none`)**: the path check is not armed, so
  `sqlite()` reaches what the user can. The rest still holds: no `-shm`
  (a WAL database is converted the same way), no symlinks or FIFOs, temp files only in `TMPDIR`, no extensions, and the
  bounds.

## Tests

- `test_qjs_sqlite` runs in-process with no sandbox armed. It covers the
  bindings and result types, the statement rules, script code that runs
  inside a call (getters and Proxies), the caps and the statement limits,
  the deadline (in a statement and in an open), the busy handler, the
  authorizer's verdicts (the `pragma_*` functions included), hostile files
  (the header table, a corrupt page, a schema past the limits, a `-wal`
  beside an empty file, a trigger that calls `load_extension`), the
  deadline inside a WAL conversion (a VFS under the sandbox VFS slows the
  `-wal`'s reads), `readfile`
  (in an opened file's schema, and a `/proc` file), the teaching errors, and
  persistence across calls.
- `test_js_sqlite_escape` runs through the real `--run-tool` child under
  `FE_CODE`, then `FE_LANDLOCK` and `FE_MOUNTNS`, with a visible skip where
  the host lacks them. It covers every route to the DB and the key, WAL:
  conversion (rows only in the `-wal` kept, the header rewritten, the
  `-wal` gone, the lock let go), the read-only refusal and the copy route
  out of a read-only grant (nothing on disk changed), a read-only file,
  busy, a `-wal` past the cap, a symlink or FIFO `-wal`, crafted `-wal`s,
  the database cap reached mid-checkpoint (a normal SQLite still reads
  every row), a `-wal` or WAL header placed under an open handle, and the
  stray `-wal` (no `-shm` may appear anywhere), the journal symlink and
  FIFO, a hot journal that names a super-journal, a symlink mid-path,
  `file:` URIs, ATTACH, `VACUUM INTO`, `load_extension`, `readfile`, the
  host's `/dev/shm`, and a single-file grant. It also covers a sort that
  spills: watched with inotify, its files appear in the scratch directory,
  and with the scratch directory missing the sort fails with no file
  anywhere. The deadline, the byte caps (a page size changed under the
  handle, a hot journal's page count, the temporary files) and the heap
  bound (at two heap sizes) are checked too. The file's header says what
  each row does with its guard removed, and which guards sit behind another
  layer that no row can get past.

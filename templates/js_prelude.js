/* The js_eval prelude: evaluated before every js_eval call, extension tool,
 * hook and cron script (qjs_eval_run, src/qjs_host_eval.c). The channel
 * runner does not load it.
 *
 * API_SPEC is the one description of the surface: help() prints it, the
 * namespace guards and option checks quote it, and test_qjs_host_eval fails
 * when it and the real bindings disagree. A row is keyed by its public name:
 * sig (call and return shape), opts (the options object's keys, checked on
 * every call), aliases (wrong option name -> what to write), also (other
 * bound names for the same function), doc (one sentence). Security and
 * bounds stay in C; nothing here can widen what a script may do.
 *
 * It runs on every call, so loading it only defines things: help text is
 * built when help() is called. */
var __console_buf = [];
(function (g) {
"use strict";

var API_SPEC = {
    http_request: {
        sig: "http_request(url, opts?) -> {status, content_type, headers, body, truncated?, error?, denied?}; with save_to {status, path, bytes}; with parse:'json' body is the parsed value",
        opts: ["method", "headers", "body", "body_file", "form", "file", "timeout", "markdownify", "save_to", "max_bytes", "parse"],
        aliases: { data: "body", json: "body: JSON.stringify(obj) to send, parse:'json' to read",
                   formData: "form: {field: value}, file: {path}", files: "file: {path, field?, name?, mime?} or an array of them",
                   upload: "body_file: 'path' (or file: {path} for a form upload)", bodyFile: "body_file",
                   timeout_ms: "timeout (seconds)", params: "a query string in the url",
                   query: "a query string in the url", responseType: "save_to:'file' for binary" },
        doc: "Synchronous HTTP. One way to send: body (a string, or a Uint8Array sent as its bytes, application/octet-stream unless you set Content-Type), body_file ('path': the file streamed with its exact Content-Length; type sniffed for images and PDF, else octet-stream), or form ({field: string | Uint8Array | {bytes, name, mime}}) with file ({path, field?, name?, mime?} or an array; field defaults to 'file', name to the file's own) as multipart/form-data — leave Content-Type out for that. Files sent come to at most 64 MiB. {{SECRET:NAME}} resolves in url, headers, a string body and form strings, never inside bytes or files. A body with no method is a POST. The response body is text (cut at 2MB with truncated:true); a binary response needs save_to:'file' (max_bytes caps it, default 64MB). timeout is seconds (default 30, max 600). headers is the final response's (after redirects): names lower-cased, a repeated header's values joined with ', ', up to 16 KiB of them. A transport failure returns status -1 and error instead of throwing. parse:'json' parses the body from its bytes, at about half the heap of JSON.parse(r.body): null when empty, and a cut or invalid body throws."
    },
    LLM: {
        sig: "LLM(prompt | {messages:[{role, content}]}, opts?) -> string; with full:true {text, model, id, status, body}",
        opts: ["system", "model", "purpose", "max_tokens", "temperature", "timeout", "images", "extra", "full"],
        aliases: { messages: "{messages:[...]} as the first argument", system_prompt: "system",
                   systemPrompt: "system", max_output_tokens: "max_tokens", image: "images",
                   tools: "extra: {tools: [...]}", timeout_ms: "timeout (seconds)" },
        doc: "One completion on your own routed models. model substring-matches a route; purpose 'utility' uses the cheaper list; images are file paths; extra merges into the provider request; timeout is seconds (default 120, max 600). Throws when every candidate fails."
    },
    sleep: {
        sig: "sleep(ms)",
        doc: "Wait ms milliseconds (between polls of an API, after a 429). It throws at once, without waiting, when ms is more than the time left before the call's timeout."
    },
    load: {
        sig: "load(path, args?) -> what the file returns",
        doc: "Run another .qjs file as a function body with args in scope and return what it returns (undefined when it returns nothing). args is your own value, not a copy, so a function or bytes pass too; {} when absent. A path starting ./ or ../ is relative to the directory of the file calling load(); any other is relative to the workspace, as fs paths are; it reads only what fs.readFile may. No cache: each call runs the file again, so load a shared helper once and pass it on in args. At most 32 different files in one run, nested 8 deep, 1 MiB each; a file that loads itself, directly or through others, throws. An error inside names the loaded file and its line."
    },
    sqlite: {
        sig: "sqlite(path, {readonly}?) -> db",
        opts: ["readonly"],
        aliases: { readOnly: "readonly", mode: "readonly: true", create: "nothing: a missing file is created unless readonly",
                   memory: "sqlite(':memory:')", timeout: "nothing: a locked database is waited on for up to 5 s" },
        doc: "Open a SQLite database file (created when missing, unless readonly) in the workspace or a path you may write, or ':memory:' for one that lasts this call. Rows stay in the file, so the data may be far bigger than the heap (a file grows to at most 64 MiB); only what a query returns enters the script. FTS5 and JSON functions are built in, and readfile(path) in SQL reads a file as a BLOB (NULL if missing; at most 2 MiB): SELECT value FROM json_each(readfile('data.json')). At most 4 open at once; each is closed when the call ends. The sandbox keeps a handle to its one file: no ATTACH, VACUUM, extensions or PRAGMAs that move files, and a symbolic link is refused. Opening a database in WAL mode converts it: the file on disk changes to rollback mode and its -wal is removed, its rows kept. That is refused while another program has the file open, and a read-only open of one is refused: copy it and its -wal with fs.copyFile and open the copy."
    },
    "db.query": {
        sig: "db.query(sql, params?, {limit}?) -> [{column: value, ...}, ...]",
        opts: ["limit"],
        aliases: { maxRows: "limit", max: "limit", rows: "limit", offset: "OFFSET in the SQL" },
        doc: "Run one statement (SELECT, or anything with RETURNING) and return its rows as objects keyed by column name (a repeated name keeps the last: use AS). params is an array for ? or an object for :name, and the count must match. Integers are numbers (beyond 2^53 a decimal string), text a string, a blob a Uint8Array (select hex(col) to return it as text), NULL null. More than limit rows (default 1000, at most 5000) or 2 MiB of values throws: add a LIMIT, or aggregate in SQL."
    },
    "db.exec": {
        sig: "db.exec(sql, params?) -> {changes, lastInsertRowid}",
        doc: "Run statements that change things (CREATE, INSERT, UPDATE, DELETE). Without params the text may hold several, run in order (one that fails stops the rest; those before it stay done); with params, exactly one. Bind values as for db.query: a number, string, boolean, null, BigInt or Uint8Array — an object or Date throws (JSON.stringify it, or d.toISOString())."
    },
    "db.transaction": {
        sig: "db.transaction(fn) -> what fn returns",
        doc: "Run fn(db) between BEGIN IMMEDIATE and COMMIT: if fn throws, ROLLBACK and the error comes back to you. Many inserts are far faster inside one transaction than each on its own."
    },
    "db.close": {
        sig: "db.close()",
        doc: "Close the database (again is harmless); any other call on it then throws."
    },
    getConfig: {
        sig: "getConfig(key) -> value | null",
        doc: "The running extension's setting for key; null when unset (always null in plain js_eval)."
    },
    help: {
        sig: "help(name?) -> string",
        doc: "This list; help('fs') for a namespace; help('fs.readFile') or help(fs.readFile) for one call."
    },
    "fs.readFile": {
        sig: "fs.readFile(path, opts?) -> string; with parse:'json' the parsed value; with bytes:true a Uint8Array", also: ["fs.readFileSync"],
        opts: ["lines", "parse", "bytes", "offset", "length", "encoding"],
        aliases: { range: "lines: [from, to]", start: "lines: [from, to], or offset with bytes:true",
                   end: "lines: [from, to]", position: "offset (with bytes:true)",
                   binary: "bytes: true", raw: "bytes: true",
                   json: "parse: 'json'", flag: "nothing: fs.readFile only reads" },
        doc: "The whole file as UTF-8 text, up to 2 MiB (a quarter of the heap when that is less); a bigger file, a directory or a FIFO throws. lines:[from, to] returns only those lines (from 1, inclusive; at most 2000 lines and 1 MiB), newlines kept, '' past the end, without holding the rest. parse:'json' returns the parsed value, built from the bytes at about half the heap of JSON.parse. bytes:true returns the file as a Uint8Array (same cap); offset and length read a slice of any file (a length of up to 4 MiB, or half the heap), and past the end is an empty one. encoding may only be 'utf8': {bytes:true} then .toBase64() or .toHex() covers the others. It throws on failure (a Node callback(err, result) as the last argument also works)."
    },
    "fs.eachLine": {
        sig: "fs.eachLine(path, fn(line, n), opts?) -> lines seen",
        opts: ["from"],
        aliases: { start: "from", line: "from" },
        doc: "Calls fn for each line (without its newline; n counts from 1), holding one line at a time whatever the file's size; fn returning false stops it. from starts at that line. A line over 1 MiB throws; it takes no callback(err), failures throw."
    },
    "fs.writeFile": {
        sig: "fs.writeFile(path, data) -> bytes written", also: ["fs.writeFileSync"],
        doc: "Replace the file with a string (as UTF-8) or the bytes of a Uint8Array, ArrayBuffer or DataView; any other object is refused. The data goes to a temporary that replaces the file whole, so a write that fails leaves the old file. To edit, read, replace and write: s.replace(old, () => text) keeps a $ in text literal and changes only the first occurrence; s.split(old).length - 1 counts occurrences when it must be exactly one."
    },
    "fs.find": {
        sig: "fs.find(dir, opts?) -> {entries: [{path, type, size, mtime}], truncated}",
        opts: ["glob", "type", "maxDepth", "limit"],
        aliases: { pattern: "glob", name: "glob", depth: "maxDepth", recursive: "maxDepth (it is recursive already)" },
        doc: "Files and directories under dir, depth first: path relative to dir, type 'file', 'dir' or 'other', mtime in seconds. glob '*.js' matches names at any depth, 'src/**/*.ts' matches paths; type 'file' or 'dir' keeps one kind; maxDepth is how many directories below dir it enters (default 16, max 32, 0 = dir's own entries); limit default 500, max 2000, and truncated is true when entries were left out. Skips .git and node_modules; a symlinked directory is entered unless it loops back."
    },
    "fs.grep": {
        sig: "fs.grep(pattern, path?, opts?) -> {matches: [{path, line, text}], truncated}",
        opts: ["glob", "ignoreCase", "literal", "maxDepth", "limit"],
        aliases: { context: "fs.readFile(path, {lines: [line - 2, line + 2]}) around a match",
                   i: "ignoreCase", flags: "a RegExp: fs.grep(/x/i, path)", include: "glob",
                   fixed: "literal", regex: "the pattern itself (a string or a RegExp)" },
        doc: "Lines matching a JS regex (a string or a RegExp; literal:true matches the string as it is) in one file, or in every file under a directory (default '.'; paths relative to it). line counts from 1; text is the line without its newline, cut to 512 bytes around the match (marked …), invalid UTF-8 as U+FFFD. Reads files of any size a line at a time (a line over 1 MiB is searched in its first 1 MiB) and skips binary ones; glob and maxDepth as for fs.find; limit default 200, max 1000, and truncated is true when matches were left out. A pattern that backtracks without end stops at the call's timeout."
    },
    "fs.readdir": {
        sig: "fs.readdir(path) -> [{name, type: 'file'|'dir'|'link'}]", also: ["fs.readdirSync"],
        doc: "The directory's entries, without . and .. — at most 5000; a bigger directory throws (fs.find(path, {maxDepth: 0, glob, limit}) lists part of it)."
    },
    "fs.rename": {
        sig: "fs.rename(from, to)", also: ["fs.renameSync"],
        doc: "Move or rename a file or directory, replacing a file at to. Both paths must be writable. Across filesystems it throws: fs.copyFile, then fs.unlink."
    },
    "fs.copyFile": {
        sig: "fs.copyFile(from, to) -> bytes copied", also: ["fs.copyFileSync"],
        doc: "Copy a file of up to 64 MiB without reading it into the script; to is replaced whole, as by fs.writeFile, so a copy that fails leaves the old one."
    },
    "fs.appendFile": {
        sig: "fs.appendFile(path, data) -> bytes written", also: ["fs.appendFileSync"],
        doc: "Add a string (as UTF-8) or bytes to the end of the file, creating it when missing. Written in place: a failure partway leaves what was written so far."
    },
    "fs.unlink": {
        sig: "fs.unlink(path)", also: ["fs.unlinkSync"],
        doc: "Delete a file (a symlink itself, not what it points at). A directory throws: fs.rmdir removes an empty one."
    },
    "fs.mkdir": {
        sig: "fs.mkdir(path, opts?)", also: ["fs.mkdirSync"],
        opts: ["recursive"],
        aliases: { mode: "nothing: the mode comes from the umask", parents: "recursive", p: "recursive" },
        doc: "Make a directory. recursive:true makes the missing ones on the way too, and an existing directory is not an error."
    },
    "fs.rmdir": {
        sig: "fs.rmdir(path)", also: ["fs.rmdirSync"],
        doc: "Remove an empty directory. There is no recursive delete: fs.unlink the files in it first."
    },
    "fs.exists": {
        sig: "fs.exists(path) -> true | false", also: ["fs.existsSync"],
        doc: "Whether the path is there (through symlinks). false too for a path outside what the sandbox lets you read."
    },
    "fs.stat": {
        sig: "fs.stat(path) -> {size, mode, mtime, isDir, isLink}", also: ["fs.statSync"],
        doc: "Follows symlinks; mtime is in seconds; throws when the path does not exist."
    },
    "fs.lstat": {
        sig: "fs.lstat(path) -> {size, mode, mtime, isDir, isLink}", also: ["fs.lstatSync"],
        doc: "fs.stat for the link itself rather than what it points at."
    },
    "fs.cwd": {
        sig: "fs.cwd() -> string",
        doc: "The working directory that relative paths resolve against."
    },
    TextEncoder: {
        sig: "TextEncoder: new TextEncoder().encode(str) -> Uint8Array",
        doc: "A string as its UTF-8 bytes (a lone surrogate becomes U+FFFD). There is no encodeInto."
    },
    TextDecoder: {
        sig: "TextDecoder: new TextDecoder('utf-8'?, opts?).decode(bytes) -> string",
        opts: ["fatal", "ignoreBOM"],
        doc: "UTF-8 bytes (Uint8Array, ArrayBuffer or DataView) as a string. Only utf-8; a leading BOM is dropped unless ignoreBOM; an invalid sequence becomes U+FFFD, or with fatal:true throws naming its offset. No streaming."
    },
    btoa: {
        sig: "btoa(latin1) -> base64",
        doc: "A string of characters up to U+00FF as base64 (Basic auth: btoa(user + ':' + pass)). For bytes use u8.toBase64(); for other text new TextEncoder().encode(s).toBase64()."
    },
    atob: {
        sig: "atob(base64) -> latin1",
        doc: "Base64 to a string of characters up to U+00FF, one per byte. For bytes use Uint8Array.fromBase64(s); then new TextDecoder().decode(u8) for UTF-8 text."
    },
    "Uint8Array.fromBase64": {
        sig: "Uint8Array.fromBase64(str, {alphabet: 'base64'|'base64url'}?) -> Uint8Array; u8.toBase64({alphabet?, omitPadding?}) -> string",
        doc: "Base64 and base64url both ways, on bytes (standard JavaScript)."
    },
    "Uint8Array.fromHex": {
        sig: "Uint8Array.fromHex(str) -> Uint8Array; u8.toHex() -> string",
        doc: "Hex both ways, on bytes (standard JavaScript; toHex is lower case)."
    },
    "crypto.hash": {
        sig: "crypto.hash(alg, data, enc?) -> string | Uint8Array",
        doc: "Digest of a string (its UTF-8) or bytes. alg: 'sha256', 'blake2b' (64 bytes) or 'blake2b-256'. enc: 'hex' (default), 'base64', 'base64url' (no padding) or 'bytes' for a Uint8Array. No SHA-1 or MD5."
    },
    "crypto.hashFile": {
        sig: "crypto.hashFile(alg, path, enc?) -> string | Uint8Array",
        doc: "crypto.hash of a file of any size, streamed from disk (none of it on the heap): an upload's x-amz-content-sha256, a download's checksum."
    },
    "crypto.hmac": {
        sig: "crypto.hmac('sha256', key, data, enc?) -> string | Uint8Array",
        doc: "HMAC-SHA256 (RFC 2104); key and data are strings or bytes, enc as for crypto.hash. Chain it with enc 'bytes' for an AWS SigV4 signing key; verify a webhook signature with crypto.timingSafeEqual. A {{SECRET:NAME}} is not resolved here: pass the key in the call's args."
    },
    "crypto.randomBytes": {
        sig: "crypto.randomBytes(n) -> Uint8Array",
        doc: "n random bytes from the system's CSPRNG (0 to 65536)."
    },
    "crypto.getRandomValues": {
        sig: "crypto.getRandomValues(typedArray) -> typedArray",
        doc: "Fills an integer typed array (at most 65536 bytes) with random values and returns it."
    },
    "crypto.randomUUID": {
        sig: "crypto.randomUUID() -> string",
        doc: "A random (version 4) UUID."
    },
    "crypto.timingSafeEqual": {
        sig: "crypto.timingSafeEqual(a, b) -> true | false",
        doc: "Compares two strings or byte arrays in time that does not depend on where they differ (for signatures); false when the lengths differ."
    },
    "XML.parse": {
        sig: "XML.parse(str) -> object", also: ["xml.parse"],
        doc: "XML/RSS/Atom to a plain object: elements as keys, attributes as '@_name', repeated siblings as arrays (a single one is not), values always strings."
    },
    "HTML.toMarkdown": {
        sig: "HTML.toMarkdown(html) -> string",
        doc: "An HTML page as markdown (scripts and styles dropped; headings, lists and links kept)."
    },
    "console.log": {
        sig: "console.log(...values)", also: ["console.warn", "console.error", "print"],
        doc: "Print a line, objects as JSON. Printed lines come before the result, or are the result when the script returns nothing."
    }
};

/* Names models reach for that do not exist here, and what to use instead. */
var MISSING = {
    require: "load('file.qjs', args) runs a .qjs file and returns what it returns (there are no modules); fs, http_request, sqlite, LLM, XML and HTML are already globals",
    Database: "use sqlite(path), without new: var db = sqlite('work.db')",
    "db.prepare": "there are no statement objects: db.query(sql, params) returns the rows, db.exec(sql, params) runs a write",
    "db.all": "use db.query(sql, params), which returns all the rows as an array",
    "db.get": "use db.query(sql, params) and take [0] (add LIMIT 1 to the SQL)",
    "db.run": "use db.exec(sql, params), which returns {changes, lastInsertRowid}",
    "db.execute": "use db.exec(sql, params) for a write, db.query(sql, params) for rows",
    fetch: "http_request(url, {method, headers, body|body_file|form|file}) is synchronous and returns {status, headers, body}",
    FormData: "pass {form: {k: v}, file: {path, field?, name?, mime?}} to http_request(url, opts)",
    Buffer: "use new TextEncoder().encode(str), Uint8Array.fromBase64(s), Uint8Array.fromHex(s), or fs.readFile(path, {bytes:true}); fs.writeFile takes a Uint8Array",
    setTimeout: "there is no event loop: code runs top to bottom, and http_request and LLM block until done; sleep(ms) waits",
    setInterval: "there is no event loop: code runs top to bottom; loop with sleep(ms) between rounds",
    "process.env": "a setting is getConfig(key), and a secret is {{SECRET:NAME}} inside a string",
    "process.cwd": "use fs.cwd()",
    "process.argv": "a file run with filename gets its arguments as args",
    "process.exit": "return a value, or throw, to end the script",
    "process.platform": "",
    "module.exports": "return your value: the last expression of inline code, or return in a file; load('file.qjs') hands the caller what the file returns",
    "fs.edit": "fs.readFile, then s.replace(old, () => text), then fs.writeFile — or the file_edit tool",
    "fs.glob": "use fs.find(dir, {glob: '*.js'})",
    "fs.globSync": "use fs.find(dir, {glob: '*.js'})",
    "fs.rm": "fs.unlink(path) for a file, fs.rmdir(path) for an empty directory; there is no recursive delete",
    "fs.rmSync": "fs.unlink(path) for a file, fs.rmdir(path) for an empty directory; there is no recursive delete",
    "fs.promises": "fs calls are synchronous: fs.readFile(path) returns the text",
    "crypto.createHash": "Node's streaming API is not here — crypto.hash('sha256', data), or crypto.hashFile('sha256', path) for a file",
    "crypto.createHmac": "Node's streaming API is not here — crypto.hmac('sha256', key, data)",
    "crypto.subtle": "the async Web Crypto API is not here — crypto.hash, crypto.hmac and crypto.timingSafeEqual are synchronous",
    "crypto.randomInt": "crypto.getRandomValues(new Uint32Array(1))[0] % n (or crypto.randomBytes(n))",
    "console.info": "use console.log",
    "console.debug": "use console.log",
    "console.dir": "use console.log"
};

/* Property names the engine and generic code probe for; a guard answers
 * them with undefined rather than an error, so returning, printing or
 * awaiting a namespace still works. */
var PROBES = { then: 1, toJSON: 1 };

var rget = Reflect.get, rapply = Reflect.apply, keys = Object.keys, own = Object.prototype.hasOwnProperty;

function names() {
    var out = keys(API_SPEC);
    keys(API_SPEC).forEach(function (k) { (API_SPEC[k].also || []).forEach(function (a) { out.push(a); }); });
    return out;
}

/* The row a public name (or one of its also names) belongs to. */
function rowName(n) {
    if (own.call(API_SPEC, n)) return n;
    var ks = keys(API_SPEC);
    for (var i = 0; i < ks.length; i++)
        if ((API_SPEC[ks[i]].also || []).indexOf(n) >= 0) return ks[i];
    return null;
}

function members(ns) {
    var p = ns + ".", out = [];
    names().forEach(function (n) {
        if (n.lastIndexOf(p, 0) === 0 && rowName(n) === n) out.push(n.slice(p.length));
    });
    return out;
}

function dist(a, b) {
    var d = [], i, j;
    for (j = 0; j <= b.length; j++) d[j] = j;
    for (i = 1; i <= a.length; i++) {
        var prev = d[0];
        d[0] = i;
        for (j = 1; j <= b.length; j++) {
            var t = d[j];
            d[j] = Math.min(d[j] + 1, d[j - 1] + 1, prev + (a[i - 1] === b[j - 1] ? 0 : 1));
            prev = t;
        }
    }
    return d[b.length];
}

/* The listed names closest to n, best first. */
function nearest(n, among, max) {
    var q = n.toLowerCase(), qs = q.slice(q.lastIndexOf(".") + 1);
    return among.map(function (c) {
        var l = c.toLowerCase(), s = l.slice(l.lastIndexOf(".") + 1);
        var score = Math.min(dist(q, l), dist(qs, s) + (l === s ? 0 : 1));
        if (s.indexOf(qs) >= 0 || qs.indexOf(s) >= 0) score = Math.min(score, 1);
        return { c: c, score: score };
    }).sort(function (x, y) { return x.score - y.score; }).slice(0, max);
}

function notAvailable(name) {
    var m = MISSING[name];
    return name + " is not available" + (m ? " — " + m : "");
}

function memberError(ns, k) {
    var name = ns + "." + k, has = members(ns);
    var msg = notAvailable(name);
    if (!own.call(MISSING, name)) {
        var near = nearest(k, has, 1)[0];
        if (near && near.score <= 2) msg += " — did you mean " + ns + "." + near.c + "?";
    }
    return new TypeError(msg + (/\?$/.test(msg) ? " " : "; ") + ns + " has " +
                         has.join(", ") + " (help('" + ns + "'))");
}

/* A namespace whose missing members throw a TypeError that names the right
 * call, instead of reading as undefined and failing later as "not a
 * function". Symbols, inherited members and PROBES pass through. */
function guard(ns) {
    return new Proxy(g[ns], {
        get: function (t, k, r) {
            if (typeof k !== "string" || k in t || own.call(PROBES, k)) return rget(t, k, r);
            throw memberError(ns, k);
        }
    });
}

/* A global that does not exist: calling it, or reading any member of it
 * (Buffer.from), throws the pointer to what does. */
function stub(name) {
    var fail = function () { throw new TypeError(notAvailable(name)); };
    return new Proxy(fail, {
        apply: fail, construct: fail,
        get: function (t, k, r) {
            if (typeof k !== "string" || k in t || own.call(PROBES, k)) return rget(t, k, r);
            throw new TypeError(notAvailable(name));
        }
    });
}

function checkOpts(name, o) {
    var row = API_SPEC[name], ks = keys(o);
    for (var i = 0; i < ks.length; i++) {
        var k = ks[i];
        if (row.opts.indexOf(k) >= 0) continue;
        var hint = row.aliases && own.call(row.aliases, k) ? row.aliases[k] : null;
        if (!hint) {
            var flat = k.toLowerCase().replace(/_/g, "");
            row.opts.forEach(function (x) { if (x.replace(/_/g, "").toLowerCase() === flat) hint = x; });
        }
        throw new TypeError(name + ": unknown option '" + k + "'" + (hint ? " — use " + hint : "") +
                            "; options are " + row.opts.join(", "));
    }
}

/* The native behind name (fn, or the global of that name), with its options
 * object (argument `at`) checked against the row first. Same name and
 * length; the native still does all of the work, and a thrown error still
 * points at the caller's line. */
function checked(name, at, fn) {
    fn = fn || g[name];
    var w = ({ [name]() {
        var o = arguments[at];
        if (o !== null && typeof o === "object") checkOpts(name, o);
        return rapply(fn, this, arguments);
    } })[name];
    Object.defineProperty(w, "length", { value: fn.length });
    return w;
}

g.http_request = checked("http_request", 1);
g.LLM = checked("LLM", 1);
g.fs.readFile = g.fs.readFileSync = checked("fs.readFile", 1, g.fs.readFile);
g.fs.eachLine = checked("fs.eachLine", 2, g.fs.eachLine);
g.fs.find = checked("fs.find", 1, g.fs.find);
g.fs.grep = checked("fs.grep", 2, g.fs.grep);
g.fs.mkdir = g.fs.mkdirSync = checked("fs.mkdir", 1, g.fs.mkdir);
g.crypto.getRandomValues = function getRandomValues(ta) {
    if (!ArrayBuffer.isView(ta) || ta instanceof DataView || /Float/.test(Object.prototype.toString.call(ta)))
        throw new TypeError("crypto.getRandomValues(typedArray): an integer typed array, e.g. new Uint8Array(16)");
    if (ta.byteLength > 65536)
        throw new RangeError("crypto.getRandomValues: at most 65536 bytes at a time");
    new Uint8Array(ta.buffer, ta.byteOffset, ta.byteLength).set(g.crypto.randomBytes(ta.byteLength));
    return ta;
};
g.fs = guard("fs");
g.crypto = guard("crypto");
g.console = guard("console");
g.HTML = guard("HTML");
g.XML = g.xml = guard("XML");

["require", "fetch", "Buffer", "FormData", "setTimeout", "setInterval", "Database"].forEach(function (n) { g[n] = stub(n); });
/* require('sqlite3') and the like: name the built-in instead. */
g.require = new Proxy(g.require, {
    apply: function (t, self, args) {
        if (/sqlite/i.test(String(args[0])))
            throw new TypeError("require('" + String(args[0]).slice(0, 40) + "') is not available —" +
                                " sqlite is built in: var db = sqlite('work.db'); db.query(sql, params)" +
                                " returns rows, db.exec(sql, params) writes");
        return rapply(t, self, args);
    }
});

/* The database handle's prototype (qjs_sqlite.c): db.query's options are
 * checked like any other call's, db.transaction is added, and a name a
 * handle does not have throws the pointer to the one it does. */
var dbProto = g.__sqlite_proto;
delete g.__sqlite_proto;
dbProto.query = checked("db.query", 2, dbProto.query);
dbProto.transaction = function transaction(fn) {
    if (typeof fn !== "function")
        throw new TypeError("db.transaction(fn): fn is a function that does the work, e.g." +
                            " db.transaction(() => rows.forEach(r => db.exec(sql, r)))");
    this.exec("BEGIN IMMEDIATE");
    var r;
    try {
        r = fn(this);
        this.exec("COMMIT");
    } catch (e) {
        try { this.exec("ROLLBACK"); } catch (e2) { /* no transaction left to end */ }
        throw e;
    }
    return r;
};
Object.setPrototypeOf(dbProto, new Proxy(Object.prototype, {
    get: function (t, k, r) {
        if (typeof k !== "string" || k in t || own.call(PROBES, k)) return rget(t, k, r);
        throw memberError("db", k);
    }
}));
g.sqlite = checked("sqlite", 1);
/* process and module keep reading as objects (process.versions is still
 * undefined for code that sniffs for Node); only the named members throw. */
g.process = {};
g.module = {};
keys(MISSING).forEach(function (n) {
    var dot = n.indexOf("."), root = n.slice(0, dot);
    if (root !== "process" && root !== "module") return;
    var fail = function () { throw new TypeError(notAvailable(n)); };
    Object.defineProperty(g[root], n.slice(dot + 1), { get: fail, set: fail });
});

/* TextEncoder and TextDecoder over the hidden UTF-8 natives (qjs_bytes.c),
 * which scripts do not see. */
var utf8 = g.__utf8;
delete g.__utf8;
var UTF8_LABELS = ["utf-8", "utf8", "unicode-1-1-utf-8"];

class TextEncoder {
    get encoding() { return "utf-8"; }
    encode(s) { return utf8.encode(s); }
    encodeInto() {
        throw new TypeError("TextEncoder.encodeInto is not available — encode(str) returns a new Uint8Array");
    }
}

class TextDecoder {
    constructor(label, o) {
        var l = label === undefined ? "utf-8" : String(label).trim().toLowerCase();
        if (UTF8_LABELS.indexOf(l) < 0) throw new RangeError("TextDecoder: only utf-8 is supported");
        if (o !== undefined && o !== null && typeof o !== "object")
            throw new TypeError("TextDecoder: options are an object {fatal, ignoreBOM}");
        if (o) checkOpts("TextDecoder", o);
        Object.defineProperty(this, "fatal", { value: !!(o && o.fatal) });
        Object.defineProperty(this, "ignoreBOM", { value: !!(o && o.ignoreBOM) });
    }
    get encoding() { return "utf-8"; }
    decode(input, o) {
        if (o && o.stream) throw new TypeError("TextDecoder: streaming decode is not supported");
        return utf8.decode(input, this.fatal, this.ignoreBOM);
    }
}

function btoa(s) {
    if (arguments.length < 1) throw new TypeError("btoa(str): the string to encode is missing");
    if (typeof s === "function" || (s !== null && typeof s === "object"))
        throw new TypeError("btoa expects a Latin-1 string — for Uint8Array/bytes use u8.toBase64()");
    s = String(s);
    var b = new Uint8Array(s.length);
    for (var i = 0; i < s.length; i++) {
        var c = s.charCodeAt(i);
        if (c > 255)
            throw new RangeError("btoa: character out of Latin-1 range at index " + i +
                                 " — encode UTF-8 first: new TextEncoder().encode(s).toBase64()");
        b[i] = c;
    }
    return b.toBase64();
}

function atob(s) {
    if (arguments.length < 1) throw new TypeError("atob(str): the base64 to decode is missing");
    var b;
    try { b = Uint8Array.fromBase64(String(s)); }
    catch (e) { throw new SyntaxError("atob: not valid base64 (" + e.message + ")"); }
    var out = "";
    for (var i = 0; i < b.length; i += 8192)
        out += String.fromCharCode.apply(null, b.subarray(i, i + 8192));
    return out;
}

g.TextEncoder = TextEncoder;
g.TextDecoder = TextDecoder;
g.btoa = btoa;
g.atob = atob;

function resolve(n) {
    var parts = n.split("."), v = g;
    for (var i = 0; i < parts.length; i++) {
        if (v === null || v === undefined || !(parts[i] in Object(v))) return undefined;
        v = v[parts[i]];
    }
    return v;
}

function detail(n) {
    var r = API_SPEC[n], out = [r.sig];
    if (r.opts) out.push("options: " + r.opts.join(", "));
    out.push(r.doc);
    if (r.also) out.push("also bound as: " + r.also.join(", "));
    return out.join("\n");
}

function listing(rows) {
    return rows.map(function (n) { return "  " + API_SPEC[n].sig; }).join("\n");
}

function help(what) {
    var all = names();
    if (what === undefined)
        return "js_eval globals (help('name') for options and detail):\n" + listing(keys(API_SPEC));
    if (typeof what !== "string") {
        for (var i = 0; i < all.length; i++)
            if (resolve(all[i]) === what) return detail(rowName(all[i]));
        var spaces = all.filter(function (n) { return n.indexOf(".") > 0; })
                        .map(function (n) { return n.slice(0, n.indexOf(".")); });
        for (i = 0; i < spaces.length; i++)
            if (resolve(spaces[i]) === what) return help(spaces[i]);
        return "help: that value is not part of the js_eval API — help() lists what is";
    }
    var row = rowName(what);
    if (row) return detail(row);
    var ms = members(what);
    if (!ms.length) {   /* a namespace known only by an also name (xml) */
        var via = all.filter(function (n) { return n.lastIndexOf(what + ".", 0) === 0; })
                     .map(rowName);
        if (via.length) return listing(via);
    }
    if (ms.length) return what + ": " + ms.join(", ") + "\n" +
        listing(ms.map(function (m) { return what + "." + m; }));
    var root = what.split(".")[0];
    if (own.call(MISSING, what) || own.call(MISSING, root) ||
        keys(MISSING).some(function (n) { return n.lastIndexOf(what + ".", 0) === 0; }))
        return notAvailable(own.call(MISSING, what) ? what : root);
    var seen = {}, near = nearest(what, all, 6).map(function (x) { return rowName(x.c); })
        .filter(function (n) { return seen[n] ? false : (seen[n] = 1); }).slice(0, 3);
    return "help: no '" + what + "' in the js_eval API. Nearest:\n" + listing(near);
}

g.help = help;
})(globalThis);

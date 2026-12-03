CC      ?= cc
# Sandbox backend (specs/portability.md, layer 3): linux = namespaces/Landlock/seccomp,
# none = no OS boundary of our own (sandboxes needing one refuse; `none` and code-checked file/js still run).
SANDBOX  ?= linux
# -Wformat-security is not in -Wall/-Wextra. Debian and Ubuntu turn it on
# through their hardening defaults, so CI enforces it whether we ask or not;
# Amazon Linux does not, which let a genuine format-string bug sit on master
# unbuilt by CI. Ask for it explicitly so a local build fails where CI fails.
# _FORTIFY_SOURCE is asked for by name: Debian and Ubuntu compilers turn it on
# by themselves at -O2 (and with it glibc's warn_unused_result on write/read),
# other distros do not, so without it CI rejects code the local build accepts.
# -U first: a compiler that predefines it would otherwise warn on redefinition.
CFLAGS  := -std=c11 -O2 -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2 -Wall -Wextra -Werror -Wformat-security -Isrc -Ivendor/sqlite3 -Ivendor/civetweb -Ivendor/quickjs -Ivendor/monocypher -Ivendor/jsmn -Ivendor/yxml
LDFLAGS := -lcurl -lm -lpthread -ldl

VERSION_COMMIT := $(shell git -C $(dir $(firstword $(MAKEFILE_LIST))) rev-parse --short HEAD 2>/dev/null || echo unknown)$(shell git -C $(dir $(firstword $(MAKEFILE_LIST))) status --porcelain --untracked-files=no 2>/dev/null | grep -q . && echo -dirty)
BUILD_DATE     := $(shell date -u +%Y-%m-%d)
# The version is the git tag, read here and nowhere else: `v0.8.0` on a tag,
# `v0.7.3-41-ge1804a0` between tags, `-dirty` with uncommitted changes — so a
# build that is not a release never names one. A checkout with no tags (CI
# clones shallow) falls back to the commit; the release job passes VERSION,
# since it knows the tag it was started for.
ifeq ($(strip $(VERSION)),)
VERSION := $(shell git -C $(dir $(firstword $(MAKEFILE_LIST))) describe --tags --always --dirty 2>/dev/null || echo unknown)
endif
CFLAGS += -DVERSION='"$(VERSION)"' -DVERSION_COMMIT='"$(VERSION_COMMIT)"' -DBUILD_DATE='"$(BUILD_DATE)"'
# debug passes its extra flags here — re-passing CFLAGS="$(CFLAGS)" through the
# recursive $(MAKE) would strip the nested quotes off the -D defines above.
CFLAGS += $(EXTRA_CFLAGS)

BUILDDIR := build

# Delete a target whose recipe fails partway. Without this, a multi-command
# recipe (e.g. the printf/xxd/printf blob headers) that dies mid-way leaves a
# truncated target that the next run treats as up to date.
.DELETE_ON_ERROR:

# Build-mode guard: build/ holds objects compiled with one CC/EXTRA_CFLAGS
# combo (e.g. plain `cc` vs. clang+sanitizers from `debug`/`test-asan`).
# Linking objects from two different combos fails with cryptic undefined
# __asan_*/__ubsan_* references. `debug` and `test-asan` clean first, but any
# other invocation (a bare `make test`, or `make build/test_foo` for a single
# binary) does not — so if the mode changed since the last build, wipe build/
# before anything compiles. Runs at parse time (not as a recipe prerequisite)
# so it can't lose an ordering race with rules that also touch build/.
BUILD_TAG := $(CC)|$(EXTRA_CFLAGS)|$(SANDBOX)
BUILD_TAGFILE := $(BUILDDIR)/.buildtag
ifneq ($(wildcard $(BUILD_TAGFILE)),)
ifneq ($(shell cat $(BUILD_TAGFILE)),$(BUILD_TAG))
$(info build mode changed — cleaning $(BUILDDIR)/)
$(shell rm -rf $(BUILDDIR))
endif
endif
$(shell mkdir -p $(BUILDDIR) && echo "$(BUILD_TAG)" > $(BUILD_TAGFILE))

TEMPLATES := $(wildcard templates/*)
# Extension bundles compiled into the binary and installed at every start
# (extension_install_builtin); the rest of extensions/ is copy-and-promote.
SHIPPED_BUNDLES := extensions/compaction extensions/web-fetch
TEMPLATES += $(foreach d,$(SHIPPED_BUNDLES),$(wildcard $(d)/*))
SRC      := $(filter-out src/net_shim.c $(filter-out $(wildcard src/sandbox_$(SANDBOX)*.c),$(wildcard src/sandbox_*.c)),$(wildcard src/*.c))
OBJ      := $(patsubst src/%.c,$(BUILDDIR)/%.o,$(SRC))
# Recursive (=): TEST_BIN/INTEG_BIN/E2E_BIN are defined below; expansion
# happens at the -include site after all of them exist. Test binaries compile
# their .c directly, so they need their own .d files — without them a header
# edit (test_util.h) leaves stale test binaries.
DEP      = $(OBJ:.o=.d) $(TEST_BIN:=.d) $(INTEG_BIN:=.d) $(E2E_BIN:=.d)

VENDOR_SRC := vendor/sqlite3/sqlite3.c vendor/sqlite3/shell.c vendor/civetweb/civetweb.c \
              vendor/quickjs/quickjs.c vendor/quickjs/cutils.c \
              vendor/quickjs/dtoa.c vendor/quickjs/libunicode.c \
              vendor/quickjs/libregexp.c \
              vendor/monocypher/monocypher.c vendor/yxml/yxml.c
VENDOR_OBJ := $(BUILDDIR)/sqlite3.o $(BUILDDIR)/sqlite3_shell.o $(BUILDDIR)/civetweb.o \
              $(BUILDDIR)/quickjs.o $(BUILDDIR)/qjs_cutils.o \
              $(BUILDDIR)/qjs_dtoa.o $(BUILDDIR)/qjs_libunicode.o \
              $(BUILDDIR)/qjs_libregexp.o \
              $(BUILDDIR)/monocypher.o $(BUILDDIR)/yxml.o \
              $(BUILDDIR)/templates.o

INTEG_SRC := $(wildcard test/test_integration_*.c)
E2E_SRC   := $(wildcard test/test_e2e_*.c)
TEST_SRC  := $(filter-out $(INTEG_SRC) $(E2E_SRC),$(wildcard test/test_*.c))
TEST_BIN  := $(patsubst test/%.c,$(BUILDDIR)/%,$(TEST_SRC))
INTEG_BIN := $(patsubst test/%.c,$(BUILDDIR)/%,$(INTEG_SRC))
E2E_BIN   := $(patsubst test/%.c,$(BUILDDIR)/%,$(E2E_SRC))

.PHONY: all clean test smoke test-integration test-e2e test-all check-gen debug test-asan bench

# Curated fast unit subset — no network, no fork. Target: a few seconds.
SMOKE := test_db test_config test_advance_session test_streak_guard \
         test_delivery test_concurrency_gate \
         test_llm_payload test_tools \
         test_session_state test_tool_file test_context_plan test_secret_scan \
         test_agent_setup test_processes test_recovery_scoping test_sandbox \
         test_sensitive test_secret_bind test_secret_store test_secret_capture \
         test_tool_secret_create test_tool_args \
         test_skills test_qjs_xml \
         test_approval_block_window test_approval_postwindow test_approval_summary \
         test_channel_intent
SMOKE_BIN := $(patsubst %,$(BUILDDIR)/%,$(SMOKE))

all: $(BUILDDIR)/cclaw $(BUILDDIR)/libcclaw.a $(BUILDDIR)/net_shim compile_commands.json

# Development build: debug symbols, no optimization, sanitizers (clang preferred for better traces)
debug: clean
	$(MAKE) all CC=clang \
	            EXTRA_CFLAGS="-O0 -U_FORTIFY_SOURCE -g3 -fno-omit-frame-pointer -fsanitize=address,undefined" \
	            LDFLAGS="$(LDFLAGS) -fsanitize=address,undefined"

# Full unit suite under ASan/UBSan — library, main binary, and every test
# binary all instrumented (a plain `make test` after `make debug` link-fails
# on mixed objects; cleaning first makes that impossible). The standard
# pre-commit sanitizer check.
test-asan: clean
	$(MAKE) test CC=clang TEST_TIMEOUT=90 \
	            EXTRA_CFLAGS="-O0 -U_FORTIFY_SOURCE -g3 -fno-omit-frame-pointer -fsanitize=address,undefined" \
	            LDFLAGS="$(LDFLAGS) -fsanitize=address,undefined"

$(BUILDDIR)/cclaw: $(OBJ) $(VENDOR_OBJ) | $(BUILDDIR)/
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(BUILDDIR)/templates.h $(BUILDDIR)/templates.c: $(TEMPLATES) scripts/gen_templates.sh scripts/schema_doc.awk | $(BUILDDIR)/
	./scripts/gen_templates.sh $(BUILDDIR)/templates.h templates $(SHIPPED_BUNDLES)

$(BUILDDIR)/templates.o: $(BUILDDIR)/templates.c $(BUILDDIR)/templates.h | $(BUILDDIR)/
	$(CC) -std=c11 -O2 -I$(BUILDDIR) -c -o $@ $<

# Objects that bake the version rebuild when it changes (a new commit or tag,
# or the tree going dirty/clean); otherwise --version reports a stale one,
# which `cclaw publish` would then sign into the channel manifest.
VERSION_STAMP := $(BUILDDIR)/version.stamp
$(shell mkdir -p $(BUILDDIR); echo "$(VERSION) $(VERSION_COMMIT) $(BUILD_DATE)" | cmp -s - $(VERSION_STAMP) 2>/dev/null || echo "$(VERSION) $(VERSION_COMMIT) $(BUILD_DATE)" > $(VERSION_STAMP))
$(addprefix $(BUILDDIR)/,main.o doctor.o tool_bootstrap.o update.o update_channel.o web.o): $(VERSION_STAMP)

$(BUILDDIR)/%.o: src/%.c $(BUILDDIR)/templates.h | $(BUILDDIR)/
	$(CC) $(CFLAGS) -I$(BUILDDIR) -MMD -MP -c -o $@ $<

$(BUILDDIR)/sandbox_linux.o: $(BUILDDIR)/net_shim_blob.h

# No extension loading anywhere in the binary: a js_eval script opens
# databases with sqlite() (src/qjs_sqlite.c), and a library SQLite can dlopen
# is one more way out of the sandbox to keep shut. The flag must be on both
# objects: the shell calls sqlite3_load_extension unless it is told the
# library has none. Cost: `cclaw sqlite3` has no .load. Both depend on the
# Makefile, so a build/ from before a flag change is not kept.
SQLITE_FLAGS := -DSQLITE_ENABLE_FTS5 -DSQLITE_ENABLE_JSON1 -DSQLITE_OMIT_LOAD_EXTENSION

$(BUILDDIR)/sqlite3.o: vendor/sqlite3/sqlite3.c Makefile | $(BUILDDIR)/
	$(CC) -std=c11 -O2 $(SQLITE_FLAGS) -c -o $@ $<

# The upstream CLI shell, renamed so it can sit next to our own main().
# SQLITE_OMIT_READLINE keeps it dependency-free (no libreadline/libedit on a
# Pogoplug); it still reads piped stdin and -cmd arguments, which is what the
# `cclaw sqlite3` verb is for. SQLITE_SHELL_INIT_PROC is upstream's hook for
# embedding: our init (src/main.c) registers cclaw_actor() on every connection
# the shell opens, at the one moment that does not trip its configure checks.
$(BUILDDIR)/sqlite3_shell.o: vendor/sqlite3/shell.c Makefile | $(BUILDDIR)/
# gnu11 + _GNU_SOURCE are load-bearing, not cosmetic: under strict -std=c11 the
# POSIX prototypes (strdup, realpath, readlink) stay hidden, so the shell's
# calls become implicit int and silently truncate returned pointers on 64-bit.
	$(CC) -std=gnu11 -D_GNU_SOURCE -O2 -Ivendor/sqlite3 -Dmain=sqlite3_shell_main -DSQLITE_OMIT_LOAD_EXTENSION \
	      -DSQLITE_SHELL_INIT_PROC=cclaw_sqlite3_shell_init \
	      -DSQLITE_OMIT_READLINE -DSQLITE_SHELL_IS_UTF8 \
	      -Wno-unused-parameter -Wno-sign-compare -c -o $@ $<

$(BUILDDIR)/civetweb.o: vendor/civetweb/civetweb.c | $(BUILDDIR)/
	$(CC) -std=c11 -O2 -DNO_SSL -DNO_CGI -DUSE_IPV6 -DNO_CACHING -Ivendor/civetweb -Wno-unused-parameter -c -o $@ $<

$(BUILDDIR)/monocypher.o: vendor/monocypher/monocypher.c | $(BUILDDIR)/
	$(CC) -std=c11 -O2 -c -o $@ $<

$(BUILDDIR)/yxml.o: vendor/yxml/yxml.c | $(BUILDDIR)/
	$(CC) -std=c11 -O2 -Ivendor/yxml -c -o $@ $<

# QuickJS compilation flags — suppress vendor warnings
QJS_CFLAGS := -std=gnu11 -O2 -Ivendor/quickjs -DCONFIG_VERSION=\"2026-06-04\" \
              -D_GNU_SOURCE \
              -Wno-unused-parameter -Wno-sign-compare -Wno-unused-variable \
              -Wno-unused-but-set-variable -Wno-implicit-fallthrough

$(BUILDDIR)/quickjs.o: vendor/quickjs/quickjs.c | $(BUILDDIR)/
	$(CC) $(QJS_CFLAGS) -c -o $@ $<

$(BUILDDIR)/qjs_cutils.o: vendor/quickjs/cutils.c | $(BUILDDIR)/
	$(CC) $(QJS_CFLAGS) -c -o $@ $<

$(BUILDDIR)/qjs_libunicode.o: vendor/quickjs/libunicode.c | $(BUILDDIR)/
	$(CC) $(QJS_CFLAGS) -c -o $@ $<

$(BUILDDIR)/qjs_libregexp.o: vendor/quickjs/libregexp.c | $(BUILDDIR)/
	$(CC) $(QJS_CFLAGS) -c -o $@ $<

$(BUILDDIR)/qjs_dtoa.o: vendor/quickjs/dtoa.c | $(BUILDDIR)/
	$(CC) $(QJS_CFLAGS) -c -o $@ $<

# net_shim: the in-sandbox end of the egress proxy (link-isolated — its own
# TU, libc only, no policy/resolver/secret symbols). Embedded as a blob; run
# from a memfd as the loopback HTTP proxy, and written into the sandbox root
# for the shell tier's `connect` mode.
$(BUILDDIR)/net_shim: src/net_shim.c | $(BUILDDIR)/
	$(CC) -std=c11 -Wall -Wextra -Werror -o $@ $< $(NET_SHIM_LDFLAGS)

$(BUILDDIR)/net_shim_blob.h: $(BUILDDIR)/net_shim
	printf 'static const unsigned char net_shim_blob[] = {\n' > $@
	xxd -i < $< >> $@
	printf '};\nstatic const unsigned int net_shim_blob_len = sizeof(net_shim_blob);\n' >> $@

# `make install` is retired — `cclaw install` (src/install.c) replaces it:
# a user systemd unit by default, `--system` for the old root-install flow.

$(BUILDDIR)/:
	mkdir -p $(BUILDDIR)

# Each test binary's output goes to a /tmp file, never to make's stdout.
# This keeps `make test | tail/grep/head` safe: leaked mock-server children
# hold the file fd, not the pipe, so readers always see EOF; and only make's
# own one-liners can take a SIGPIPE.
# Several unit tests (test_run_tool_escape, test_sandbox_mounts, ...) fork
# build/cclaw via --run-tool, so the binary must be fresh — depend on it so a
# stale build/cclaw can't slip in.
# Seconds each unit suite may run. test-asan raises it: instrumented code is
# several times slower, and a slow pass is not a hang.
TEST_TIMEOUT ?= 20
test: $(TEST_BIN) $(BUILDDIR)/cclaw
	@fail=0; for t in $(TEST_BIN); do \
		out="/tmp/cclaw_$$(basename $$t).txt"; \
		timeout $(TEST_TIMEOUT) ./$$t > $$out 2>&1; rc=$$?; \
		if [ $$rc -eq 0 ]; then echo "PASS $$t (→ $$out)"; \
		elif [ $$rc -eq 124 ]; then echo "TIMEOUT $$t (killed after $(TEST_TIMEOUT)s → $$out)"; tail -20 $$out | sed 's/^/  | /'; fail=1; \
		else echo "FAIL $$t (exit $$rc → $$out)"; tail -20 $$out | sed 's/^/  | /'; fail=1; fi; \
	done; \
	if [ $$fail -eq 0 ]; then echo "All unit tests passed ($(words $(TEST_BIN)) suites)"; fi; \
	exit $$fail

# Fast smoke subset — same per-binary capture/report loop as `test`.
smoke: $(SMOKE_BIN)
	@fail=0; for t in $(SMOKE_BIN); do \
		out="/tmp/cclaw_$$(basename $$t).txt"; \
		timeout 20 ./$$t > $$out 2>&1; rc=$$?; \
		if [ $$rc -eq 0 ]; then echo "PASS $$t (→ $$out)"; \
		elif [ $$rc -eq 124 ]; then echo "TIMEOUT $$t (killed after 20s → $$out)"; tail -20 $$out | sed 's/^/  | /'; fail=1; \
		else echo "FAIL $$t (exit $$rc → $$out)"; tail -20 $$out | sed 's/^/  | /'; fail=1; fi; \
	done; \
	if [ $$fail -eq 0 ]; then echo "Smoke passed ($(words $(SMOKE_BIN)) suites)"; fi; \
	exit $$fail

test-integration: $(INTEG_BIN) $(BUILDDIR)/cclaw
	@fail=0; for t in $(INTEG_BIN); do \
		out="/tmp/cclaw_$$(basename $$t).txt"; \
		timeout 45 ./$$t > $$out 2>&1; rc=$$?; \
		lines=$$(wc -l < $$out); \
		if [ $$rc -eq 0 ]; then echo "PASS $$t ($$lines lines → $$out)"; \
		elif [ $$rc -eq 124 ]; then echo "TIMEOUT $$t (killed after 45s, $$lines lines → $$out)"; fail=1; \
		else echo "FAIL $$t (exit $$rc, $$lines lines → $$out)"; tail -20 $$out | sed 's/^/  | /'; fail=1; fi; \
	done; exit $$fail

test-e2e: $(E2E_BIN)
	@fail=0; for t in $(E2E_BIN); do \
		out="/tmp/cclaw_$$(basename $$t).txt"; \
		timeout 120 ./$$t > $$out 2>&1; rc=$$?; \
		if [ $$rc -eq 0 ]; then echo "PASS $$t (→ $$out)"; \
		elif [ $$rc -eq 124 ]; then echo "TIMEOUT $$t (killed after 120s → $$out)"; fail=1; \
		else echo "FAIL $$t (exit $$rc → $$out)"; tail -20 $$out | sed 's/^/  | /'; fail=1; fi; \
	done; exit $$fail

# Verify the checked-in secret-scan headers match the generator output.
# Dev-only (needs python3) — skipped silently when python3 is absent, so
# embedded builds never grow a python dependency.
check-gen:
	@command -v python3 >/dev/null 2>&1 || { echo "check-gen: skipped (no python3)"; exit 0; }; \
	cp src/secret_scan_ac.h /tmp/cclaw_checkgen_ac.h; \
	cp src/secret_scan_rules.h /tmp/cclaw_checkgen_rules.h; \
	python3 scripts/gen_secret_scan.py >/dev/null 2>&1; \
	if cmp -s src/secret_scan_ac.h /tmp/cclaw_checkgen_ac.h && \
	   cmp -s src/secret_scan_rules.h /tmp/cclaw_checkgen_rules.h; then \
		echo "check-gen: secret-scan headers in sync"; \
	else \
		cp /tmp/cclaw_checkgen_ac.h src/secret_scan_ac.h; \
		cp /tmp/cclaw_checkgen_rules.h src/secret_scan_rules.h; \
		echo "check-gen: STALE — rerun 'python3 scripts/gen_secret_scan.py' and commit"; \
		exit 1; \
	fi

test-all: test test-integration check-gen

LIB_OBJ := $(filter-out $(BUILDDIR)/main.o,$(OBJ))
$(BUILDDIR)/libcclaw.a: $(LIB_OBJ) $(VENDOR_OBJ) | $(BUILDDIR)/
	rm -f $@
	$(AR) rcs $@ $^

# Test scaffolding ignores the result of its own setup and cleanup calls
# (system("rm -rf ..."), chdir) on purpose; shipped code may not.
TEST_CFLAGS := $(CFLAGS) -Wno-unused-result

$(BUILDDIR)/mock_server.o: test/mock_server.c | $(BUILDDIR)/
	$(CC) $(TEST_CFLAGS) -c -o $@ $<

$(BUILDDIR)/libtest.a: $(BUILDDIR)/mock_server.o
	rm -f $@
	$(AR) rcs $@ $^

$(BUILDDIR)/test_%: test/test_%.c $(BUILDDIR)/libcclaw.a $(BUILDDIR)/libtest.a | $(BUILDDIR)/
	$(CC) $(TEST_CFLAGS) -I$(BUILDDIR) -MMD -MP -o $@ $< $(BUILDDIR)/libtest.a $(BUILDDIR)/libcclaw.a $(LDFLAGS)


# Paid measurement tool, not a test — never picked up by any suite.
# Usage: BENCH_MODELS="a,b,c" make bench (shortlist via scripts/find_providers.py)
$(BUILDDIR)/bench_providers: test/bench_providers.c $(BUILDDIR)/libcclaw.a $(BUILDDIR)/libtest.a | $(BUILDDIR)/
	$(CC) $(CFLAGS) -I$(BUILDDIR) -MMD -MP -o $@ $< $(BUILDDIR)/libtest.a $(BUILDDIR)/libcclaw.a $(LDFLAGS)

bench: $(BUILDDIR)/bench_providers
	./$(BUILDDIR)/bench_providers

compile_commands.json: $(BUILDDIR)/templates.h
	@echo "[" > $@
	@# CFLAGS has -D...='"x"' — quoting meant for clangd to re-tokenize later,
	@# same as a real shell would. So the stored JSON must keep those quotes,
	@# only escaped for JSON (" -> \"), NOT resolved now. $(subst) works on
	@# raw text (no shell involved), so it can't have the collision below.
	@# It emits \\\" (4 chars) per quote because the printf line still wraps
	@# this in "..." — the shell's own \" unescape then collapses it to the
	@# \" (2 chars) that's actually valid JSON.
	@first=1; for f in $(SRC); do \
		[ $$first -eq 0 ] && printf ",\n" >> $@; first=0; \
		printf '  {"directory":"%s","file":"%s","command":"%s %s -I%s -c %s"}' \
			"$(CURDIR)" "$$f" "$(CC)" "$(subst ",\\\",$(CFLAGS))" "$(BUILDDIR)" "$$f" >> $@; \
	done
	@printf "\n]\n" >> $@
	@echo "Generated $@ ($(words $(SRC)) entries)"

clean:
	rm -rf $(BUILDDIR)

-include $(DEP)
